// Tests of "Upload algorithm" natively: the .FLM port (against flm.py's
// record), the project file, JSON, HTTP and the upload against
// tests/fake_admin.py. Run by tests/run_tests.py:
//   upload_test <test.FLM> <record from flm.py> <fake admin port>

#include "flm.h"
#include "flm_upload.h"
#include "http_client.h"
#include "i18n.h"
#include "json.h"
#include "keil_project.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

int failures = 0;
int checks = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        checks++;                                                                    \
        if (!(cond)) {                                                               \
            failures++;                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                            \
    } while (0)

#define CHECK_EQ(a, b)                                                                                    \
    do {                                                                                                  \
        checks++;                                                                                         \
        auto va = (a);                                                                                    \
        auto vb = (b);                                                                                    \
        if (!(va == vb)) {                                                                                \
            failures++;                                                                                   \
            fprintf(stderr, "%s:%d: CHECK_EQ failed: %s == %s (0x%llx vs 0x%llx)\n", __FILE__, __LINE__, #a, \
                    #b, static_cast<unsigned long long>(va), static_cast<unsigned long long>(vb));        \
        }                                                                                                 \
    } while (0)

bool Contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

std::vector<uint8_t> ReadAll(const char* path) {
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

// The same name and RAM as run_tests.py gives flm.py's build_record
constexpr char kRecordName[] = "测试 STM32X072RB";
constexpr uint32_t kRamStart = 0x20000000;
constexpr uint32_t kRamSize = 0xC00;

void TestFlm(const std::vector<uint8_t>& data, const std::vector<uint8_t>& expected) {
    printf("flm\n");
    flm::Algorithm f;
    std::string error;
    CHECK(flm::Parse(data, 0, &f, &error));
    CHECK(f.device == "Test 128KB Flash");
    CHECK_EQ(f.start, 0x08000000u);
    CHECK_EQ(f.size, 0x20000u);
    CHECK_EQ(f.page, 1024u);
    CHECK_EQ(f.empty, 0xFFu);
    CHECK_EQ(f.sectors.size(), 2u);
    CHECK_EQ(f.erase_chip, flm::kNoEntry);
    CHECK_EQ(f.required_ram, 1392u);
    CHECK(flm::DescribeSectors(f) == "16 KB x 4, 64 KB");
    // Byte for byte what flm.py (and so the admin page) builds
    std::vector<uint8_t> record = flm::BuildRecord(f, kRecordName, kRamStart, kRamSize);
    CHECK_EQ(record.size(), expected.size());
    CHECK(record == expected);

    // Not an algorithm, cut short, damaged
    std::vector<uint8_t> text(100, 'x');
    CHECK(!flm::Parse(text, 0, &f, &error));
    CHECK(error == "not an ELF file");
    std::vector<uint8_t> cut(data.begin(), data.begin() + data.size() / 2);
    CHECK(!flm::Parse(cut, 1, &f, &error));
    CHECK(error == "文件不完整或已损坏");
    for (size_t at = 52; at < data.size(); at += 7) {  // Must never crash
        std::vector<uint8_t> broken = data;
        broken[at] ^= 0xA5;
        flm::Parse(broken, 0, &f, &error);
    }
    CHECK(flm::CutUtf8("测试", 4) == "测");
    CHECK(flm::CutUtf8("abc", 3) == "abc");
    CHECK(flm::SizeText(0x80000) == "512 KB");
    CHECK(flm::SizeText(0x200000) == "2 MB");
    CHECK(flm::SizeText(3000) == "3000 B");
}

void TestProject() {
    printf("project\n");
    const std::string xml = R"(<?xml version="1.0" encoding="UTF-8" standalone="no" ?>
<Project>
  <Targets>
    <Target>
      <TargetName>Debug</TargetName>
      <TargetOption><TargetCommonOption>
          <Device>STM32F103C8</Device>
          <Vendor>STMicroelectronics</Vendor>
          <PackID>Keil.STM32F1xx_DFP.2.4.1</PackID>
          <Cpu>IRAM(0x20000000,0x00005000) IROM(0x08000000,0x00010000) CPUTYPE("Cortex-M3") CLOCK(12000000) ELITTLE</Cpu>
          <FlashDriverDll>UL2CM3(-S0 -C0 -P0 -FD20000000 -FC1000 -FN1 -FF0STM32F10x_128 -FS08000000 -FL020000 -FP0($$Device:STM32F103C8$Flash\STM32F10x_128.FLM))</FlashDriverDll>
      </TargetCommonOption></TargetOption>
    </Target>
    <Target>
      <TargetName>R&amp;D</TargetName>
      <TargetOption><TargetCommonOption>
          <Device>GD32F303CC</Device>
          <Vendor>GigaDevice</Vendor>
          <PackID>GigaDevice.GD32F30x_DFP.2.2.0</PackID>
          <Cpu>IRAM(0x20000000,0xC000) IROM(0x08000000,0x40000) CPUTYPE("Cortex-M4") FPU2</Cpu>
          <FlashDriverDll>UL2CM3(-S0 -C0 -P0 -FD20000000 -FC800 -FN1 -FF0GD32F30x_CL -FS08000000 -FL040000 -FP0($$Device:GD32F303CC$Flash\My Algos\GD32F30x_CL.FLM))</FlashDriverDll>
      </TargetCommonOption></TargetOption>
    </Target>
  </Targets>
</Project>)";
    keil_project::Device d;
    CHECK(keil_project::ReadDevice(xml, "", &d));  // No name: the first
    CHECK(d.target == "Debug");
    CHECK(d.name == "STM32F103C8");
    CHECK(d.pack_id == "Keil.STM32F1xx_DFP.2.4.1");
    CHECK(d.algorithm == "$$Device:STM32F103C8$Flash\\STM32F10x_128.FLM");
    CHECK(d.has_algorithm_ram);
    CHECK_EQ(d.algorithm_ram_start, 0x20000000u);
    CHECK_EQ(d.algorithm_ram_size, 0x1000u);
    CHECK(d.has_iram);
    CHECK_EQ(d.iram_size, 0x5000u);

    CHECK(keil_project::ReadDevice(xml, "R&D", &d));
    CHECK(d.name == "GD32F303CC");
    CHECK(d.algorithm == "$$Device:GD32F303CC$Flash\\My Algos\\GD32F30x_CL.FLM");  // Spaces in the path

    CHECK_EQ(d.algorithm_ram_size, 0x800u);
    CHECK(keil_project::ReadDevice(xml, "nothing like it", &d));
    CHECK(d.target == "Debug");
    CHECK(!keil_project::ReadDevice("<Project/>", "", &d));

    // Old project: no pack, no -FP
    CHECK(keil_project::ReadDevice("<Target><TargetName>T</TargetName><Device>LPC1768</Device>"
                                   "<FlashDriverDll>UL2CM3(-O207 -FD10000000 -FC800 -FN1 -FF0LPC_IAP_512 "
                                   "-FS00 -FL080000)</FlashDriverDll></Target>",
                                   "", &d));
    CHECK(d.pack_id.empty());
    CHECK(d.algorithm == "LPC_IAP_512");
    CHECK(!d.has_iram);

    std::string vendor, name, version;
    CHECK(keil_project::SplitPackId("Keil.STM32F1xx_DFP.2.4.1", &vendor, &name, &version));
    CHECK(vendor == "Keil" && name == "STM32F1xx_DFP" && version == "2.4.1");
    CHECK(!keil_project::SplitPackId("nopack", &vendor, &name, &version));

    auto c = keil_project::Candidates("$$Device:X$Flash\\a.FLM", "P:\\Keil\\X_DFP\\1.0.0", "C:\\Keil", "D:\\prj");
    CHECK(c.size() == 1 && c[0] == "P:\\Keil\\X_DFP\\1.0.0\\Flash\\a.FLM");
    CHECK(keil_project::Candidates("$$Device:X$Flash\\a.FLM", "", "C:\\Keil", "D:\\prj").empty());
    c = keil_project::Candidates("LPC_IAP_512", "", "C:\\Keil", "D:\\prj");
    CHECK(c.size() == 1 && c[0] == "C:\\Keil\\ARM\\Flash\\LPC_IAP_512.FLM");
    c = keil_project::Candidates("algo\\my.FLM", "", "C:\\Keil", "D:\\prj");
    CHECK(c.size() == 2 && c[0] == "D:\\prj\\algo\\my.FLM" && c[1] == "C:\\Keil\\ARM\\Flash\\algo\\my.FLM");
    c = keil_project::Candidates("E:\\algos\\my.FLM", "", "C:\\Keil", "D:\\prj");
    CHECK(c.size() == 1 && c[0] == "E:\\algos\\my.FLM");
    c = keil_project::Candidates("$KARM\\Flash\\x.FLM", "", "C:\\Keil", "");
    CHECK(c.size() == 1 && c[0] == "C:\\Keil\\ARM\\Flash\\x.FLM");

    CHECK(keil_project::VersionLess("2.9.1", "2.10.0"));
    CHECK(!keil_project::VersionLess("2.10.0", "2.9.1"));
    CHECK(!keil_project::VersionLess("1.2.3", "1.2.3"));

    // An empty <FlashDriverDll>: the debug drivers' in the .uvoptx (UL2CM3's first)
    const std::string options = R"(<ProjectOpt>
  <Target>
    <TargetName>project</TargetName>
    <TargetOption>
      <TargetDriverDllRegistry>
        <SetRegEntry><Number>0</Number><Key>DLGUARM</Key><Name></Name></SetRegEntry>
        <SetRegEntry>
          <Number>0</Number>
          <Key>JL2CM3</Key>
          <Name>-U602713339 -O78 -S6 -A0 -C0 -TIP8 -TB1 -TFE0 -FO15 -FD20000000 -FC8000 -FN1 -FF0STM32L4xx_256.FLM -FS08000000 -FL040000 -FP0($$Device:STM32L431CCTx$CMSIS\Flash\STM32L4xx_256.FLM)</Name>
        </SetRegEntry>
        <SetRegEntry>
          <Number>0</Number>
          <Key>UL2CM3</Key>
          <Name>UL2CM3(-S0 -C0 -P0 -FD20000000 -FC4000 -FN1 -FF0STM32L4xx_256 -FS08000000 -FL040000 -FP0($$Device:STM32L431CCTx$CMSIS\Flash\STM32L4xx_256.FLM))</Name>
        </SetRegEntry>
      </TargetDriverDllRegistry>
    </TargetOption>
  </Target>
  <Target>
    <TargetName>other</TargetName>
    <TargetOption><TargetDriverDllRegistry>
        <SetRegEntry><Number>0</Number><Key>JL2CM3</Key><Name>-FD20000000 -FC1000 -FN1 -FF0Other.FLM</Name></SetRegEntry>
    </TargetDriverDllRegistry></TargetOption>
  </Target>
</ProjectOpt>)";
    keil_project::Device o;
    CHECK(keil_project::ReadOptionsAlgorithm(options, "project", &o));
    CHECK(o.algorithm == "$$Device:STM32L431CCTx$CMSIS\\Flash\\STM32L4xx_256.FLM");
    CHECK(o.has_algorithm_ram);
    CHECK_EQ(o.algorithm_ram_size, 0x4000u);  // UL2CM3's
    o = keil_project::Device();
    CHECK(keil_project::ReadOptionsAlgorithm(options, "other", &o));
    CHECK(o.algorithm == "Other.FLM");
    CHECK_EQ(o.algorithm_ram_size, 0x1000u);
    o = keil_project::Device();
    CHECK(!keil_project::ReadOptionsAlgorithm("<ProjectOpt><Target><TargetName>x</TargetName></Target></ProjectOpt>",
                                              "x", &o));
    CHECK(o.algorithm.empty());

    // What µVision gives for the project
    using Files = std::vector<std::string>;
    CHECK(keil_project::ProjectFiles("").empty());
    CHECK(keil_project::ProjectFiles("C:\\p\\a.uvprojx") == Files({"C:\\p\\a.uvprojx", "C:\\p\\a.uvproj"}));
    CHECK(keil_project::ProjectFiles("C:\\p\\a.UVPROJ")[0] == "C:\\p\\a.UVPROJ");
    CHECK(keil_project::ProjectFiles("C:\\p\\a.UVPROJ")[1] == "C:\\p\\a.uvprojx");
    CHECK(keil_project::ProjectFiles("C:\\p\\a") == Files({"C:\\p\\a.uvprojx", "C:\\p\\a.uvproj"}));
    CHECK(keil_project::ProjectFiles("C:\\p.uv\\a.uvguix.rios")[0] == "C:\\p.uv\\a.uvprojx");  // Not the folder's
    CHECK(keil_project::ProjectFiles("C:\\p\\a.uvoptx")[1] == "C:\\p\\a.uvproj");
}

void TestJson() {
    printf("json\n");
    json::Value v;
    CHECK(json::Parse(R"( {"a": [1, -2.5e1, true, null], "s": "x\"\u4e2d\ud83d\ude00", "o": {}} )", &v));
    CHECK(v["a"].items.size() == 4);
    CHECK(v["a"].items[1].Number() == -25);
    CHECK(v["a"].items[2].IsTrue());
    CHECK(v["a"].items[3].IsNull());
    CHECK(v["s"].String() == "x\"中\xF0\x9F\x98\x80");
    CHECK(v["o"].type == json::Value::kObject);
    CHECK(v["missing"]["deeper"].IsNull());
    CHECK(!json::Parse("{\"a\":}", &v));
    CHECK(!json::Parse("[1,2", &v));
    CHECK(!json::Parse("{} x", &v));
    CHECK(!json::Parse(std::string(100, '['), &v));  // Too deep
    CHECK(http::Base64("admin:pw") == "YWRtaW46cHc=");
    CHECK(http::Base64("ab") == "YWI=");
    CHECK(http::Base64("") == "");
}

// The fake admin's settings (POST /test/set) and state (GET /test/state)
void Set(int port, const std::string& body) {
    http::Response response;
    std::string error;
    CHECK(http::Request("127.0.0.1", port, "POST", "/test/set", {"Content-Type: application/json"}, body, 3000,
                        &response, &error));
    CHECK_EQ(response.status, 200);
}

json::Value State(int port) {
    http::Response response;
    std::string error;
    json::Value state;
    CHECK(http::Request("127.0.0.1", port, "GET", "/test/state", {}, "", 3000, &response, &error));
    CHECK(json::Parse(response.body, &state));
    return state;
}

void TestUpload(const std::vector<uint8_t>& data, int port) {
    printf("upload\n");
    flm_upload::Request request;
    request.host = "127.0.0.1";
    request.port = port;
    std::string error;
    CHECK(flm::Parse(data, 0, &request.algorithm, &error));
    request.name = request.algorithm.device;
    request.ram_start = 0x20000000;
    request.ram_size = 0x1000;

    // The debugger has a password: asked for, a wrong one asked again
    Set(port, R"({"password": "s3cret"})");
    std::vector<bool> asked;
    std::vector<std::string> questions;
    flm_upload::Callbacks callbacks;
    callbacks.ask_password = [&](bool wrong, std::string* password) {
        asked.push_back(wrong);
        *password = asked.size() == 1 ? "guess" : "s3cret";
        return true;
    };
    callbacks.confirm = [&](const std::string& question) {
        questions.push_back(question);
        return false;
    };
    std::string password;
    flm_upload::Result result = flm_upload::Upload(request, 0, callbacks, &password);
    printf("  %s\n", result.text.c_str());
    CHECK(result.ok);
    CHECK_EQ(result.id, 0);
    CHECK(asked.size() == 2 && !asked[0] && asked[1]);
    CHECK(password == "s3cret");
    CHECK(Contains(result.text, "Stored in the debugger as #0 Test 128KB Flash."));
    CHECK(Contains(result.text, "Bound to the connected chip"));
    json::Value state = State(port);
    CHECK_EQ(state["items"].items.size(), 1u);
    CHECK_EQ(state["bound"].Number(-1), 0);
    std::vector<uint8_t> record = flm::BuildRecord(request.algorithm, request.name, 0x20000000, 0x1000);
    std::string hex;
    for (uint8_t b : record) {
        char digits[3];
        snprintf(digits, sizeof(digits), "%02x", b);
        hex += digits;
    }
    CHECK(state["records"].items.size() == 1 && state["records"].items[0].String() == hex);
    bool posted_with_bind = false;
    for (const auto& line : state["log"].items) {
        posted_with_bind = posted_with_bind || line.String() == "POST /api/flm?bind=1 200";
    }
    CHECK(posted_with_bind);

    // Again: the password is known, the algorithm is not stored twice
    asked.clear();
    result = flm_upload::Upload(request, 1, callbacks, &password);
    printf("  %s\n", result.text.c_str());
    CHECK(result.ok);
    CHECK(asked.empty());
    CHECK(Contains(result.text, "调试器里已有这个算法：#0"));
    CHECK_EQ(State(port)["items"].items.size(), 1u);
    // Renamed in the admin page: still the same algorithm (same code), kept
    // under its new name
    Set(port, R"({"rename": [0, "改过的名字"]})");
    result = flm_upload::Upload(request, 1, callbacks, &password);
    CHECK(result.ok);
    CHECK(Contains(result.text, "调试器里已有这个算法：#0 改过的名字"));
    CHECK_EQ(State(port)["items"].items.size(), 1u);
    CHECK(State(port)["items"].items[0]["name"].String() == "改过的名字");

    // Another one (other RAM): bound instead of the first
    request.ram_size = 0x2000;
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK_EQ(result.id, 1);
    CHECK(Contains(result.text, "The chip was bound to 改过的名字 before."));

    // Cancelled at the password
    password = "old";
    callbacks.ask_password = [&](bool wrong, std::string*) {
        asked.push_back(wrong);
        return false;
    };
    asked.clear();
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(!result.ok && result.cancelled);
    CHECK(asked.size() == 1 && asked[0]);  // "old" was refused
    password = "s3cret";

    // No chip
    Set(port, R"({"chip": false})");
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(!result.ok && !result.cancelled);
    CHECK(Contains(result.text, "not connected to a chip"));
    Set(port, R"({"chip": true})");

    // A built-in driver would be replaced: asked, declined
    Set(port, R"j({"builtin": "STM32F4 (built-in)"})j");
    request.ram_size = 0x3000;
    questions.clear();
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.cancelled);
    CHECK(questions.size() == 1 && Contains(questions[0], "STM32F4 (built-in)"));
    CHECK_EQ(State(port)["items"].items.size(), 2u);
    // Accepted
    callbacks.confirm = [](const std::string&) { return true; };
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK_EQ(result.id, 2);

    // Full
    Set(port, R"({"capacity": 3})");
    request.ram_size = 0x4000;
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(!result.ok);
    CHECK(Contains(result.text, "all 3 places"));
    Set(port, R"({"capacity": 9})");

    // The debugger refuses it, with its reason
    Set(port, R"({"add_error": "算法校验失败"})");
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(!result.ok);
    CHECK(Contains(result.text, "Not stored: 算法校验失败"));
    Set(port, R"({"add_error": ""})");

    // Stored, but binding failed
    Set(port, R"({"bind_error": "读不到芯片特征"})");
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(!result.ok);
    CHECK(Contains(result.text, "Stored as #3 Test 128KB Flash, but not bound to the chip: 读不到芯片特征"));
    Set(port, R"({"bind_error": ""})");

    // Another algorithm forced for every chip
    Set(port, R"({"forced": 0})");
    request.ram_size = 0x5000;
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK(Contains(result.text, "the chip uses #0 now"));
    Set(port, R"({"forced": -1, "password": ""})");

    // Another build of the same algorithm (same size, other code): stored
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK(Contains(result.text, "already holds this algorithm as #4"));
    request.algorithm.image[0] ^= 0xFF;
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK_EQ(result.id, 5);
    // Same code, other sector table or timeout: another algorithm too
    request.algorithm.to_prog += 1;
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK_EQ(result.id, 6);
    // Firmware without algo_crc cannot tell that one apart
    Set(port, R"({"with_algo_crc": false})");
    request.algorithm.to_prog += 1;
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK(Contains(result.text, "already holds this algorithm as #5"));
    request.algorithm.to_prog -= 2;
    Set(port, R"({"with_algo_crc": true})");
    // Older firmware tells no CRC: told apart by the rest and the name
    Set(port, R"({"with_crc": false})");
    request.algorithm.image[1] ^= 0xFF;
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK(Contains(result.text, "already holds this algorithm"));
    size_t stored = State(port)["items"].items.size();
    for (size_t i = 0; i < stored; i++) {
        Set(port, "{\"rename\": [" + std::to_string(i) + ", \"Renamed\"]}");
    }
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK(!Contains(result.text, "already holds this algorithm"));
    CHECK_EQ(State(port)["items"].items.size(), stored + 1);
    Set(port, R"({"with_crc": true})");
    request.algorithm.image[1] ^= 0xFF;

    // Name and device longer than the record keeps (63 bytes): the stored
    // one is still recognized
    request.name = std::string(70, 'N');
    request.algorithm.device = std::string(70, 'D');
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK_EQ(result.id, 8);
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(result.ok);
    CHECK(Contains(result.text, "already holds this algorithm as #8"));
    CHECK_EQ(State(port)["items"].items.size(), 9u);

    // No debugger there
    request.port = 1;
    result = flm_upload::Upload(request, 0, callbacks, &password);
    CHECK(!result.ok && !result.cancelled);
    CHECK(Contains(result.text, "Not stored: "));
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: upload_test <test.FLM> <expected record> <fake admin port>\n");
        return 2;
    }
    std::vector<uint8_t> data = ReadAll(argv[1]);
    TestFlm(data, ReadAll(argv[2]));
    TestProject();
    TestJson();
    TestUpload(data, atoi(argv[3]));
    printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
