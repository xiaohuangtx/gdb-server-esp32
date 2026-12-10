// The settings dialog's "Upload algorithm": finds the device's pack and the
// project's default algorithm, asks for the .FLM, stores it in the debugger

#include "upload_algorithm.h"

#include "flm.h"
#include "flm_upload.h"
#include "i18n.h"
#include "keil_project.h"
#include "resource.h"

#include <commdlg.h>

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

constexpr size_t kMaxFileSize = 8 << 20;  // An .FLM is a few KB

// The admin password that worked, for this µVision run (never saved)
std::string saved_password;

std::wstring Wide(const std::string& text, UINT page = CP_UTF8) {
    int n = MultiByteToWideChar(page, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) {
        MultiByteToWideChar(page, 0, text.data(), static_cast<int>(text.size()), &out[0], n);
    }
    return out;
}

std::string Utf8(const std::wstring& text) {
    int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr,
                                nullptr);
    std::string out(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &out[0], n, nullptr, nullptr);
    }
    return out;
}

bool IsFile(const std::wstring& path) {
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

bool IsFolder(const std::wstring& path) {
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring Parent(std::wstring path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : path.substr(0, slash);
}

std::wstring FileName(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

bool ReadFile(const std::wstring& path, std::vector<uint8_t>* data) {
    FILE* file = _wfopen(path.c_str(), L"rb");
    if (file == nullptr) {
        return false;
    }
    data->clear();
    uint8_t buffer[65536];
    size_t n;
    while ((n = fread(buffer, 1, sizeof(buffer), file)) > 0 && data->size() <= kMaxFileSize) {
        data->insert(data->end(), buffer, buffer + n);
    }
    bool ok = !ferror(file) && data->size() <= kMaxFileSize;
    fclose(file);
    return ok;
}

std::wstring Environment(const wchar_t* name) {
    wchar_t value[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(name, value, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(value) : std::wstring();
}

// The Keil folder (with TOOLS.INI): the driver is <Keil>\ARM\BIN\GdbEsp32.dll
std::wstring KeilFolder(HINSTANCE instance, const ProjectContext& project) {
    wchar_t path[MAX_PATH] = {};
    std::vector<std::wstring> candidates;
    if (GetModuleFileNameW(instance, path, MAX_PATH) > 0) {
        candidates.push_back(Parent(Parent(Parent(path))));
    }
    if (!project.tool_root.empty()) {  // <Keil>\ARM
        candidates.push_back(Parent(Wide(project.tool_root, CP_ACP)));
    }
    for (const auto& folder : candidates) {
        if (!folder.empty() && IsFile(folder + L"\\TOOLS.INI")) {
            return folder;
        }
    }
    return L"";
}

// Where packs are installed, as µVision would look first
std::vector<std::wstring> PackRoots(const std::wstring& keil) {
    std::vector<std::wstring> roots;
    if (!keil.empty()) {
        wchar_t value[MAX_PATH] = {};
        GetPrivateProfileStringW(L"UV2", L"RTEPATH", L"", value, MAX_PATH, (keil + L"\\TOOLS.INI").c_str());
        std::wstring rte = value;
        if (rte.size() >= 2 && rte.front() == L'"' && rte.back() == L'"') {
            rte = rte.substr(1, rte.size() - 2);
        }
        roots.push_back(rte);
    }
    roots.push_back(Environment(L"CMSIS_PACK_ROOT"));
    std::wstring local = Environment(L"LOCALAPPDATA");
    if (!local.empty()) {
        roots.push_back(local + L"\\Arm\\Packs");
    }
    if (!keil.empty()) {
        roots.push_back(keil + L"\\ARM\\PACK");
    }
    std::vector<std::wstring> out;
    for (auto& root : roots) {
        while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) {
            root.pop_back();
        }
        if (!root.empty() && IsFolder(root)) {
            out.push_back(root);
        }
    }
    return out;
}

// The newest version folder in a pack's folder
std::wstring NewestVersion(const std::wstring& folder) {
    WIN32_FIND_DATAW found;
    HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) {
        return L"";
    }
    std::string newest;
    do {
        std::string name = Utf8(found.cFileName);
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && name != "." && name != ".." &&
            name.find_first_of("0123456789") == 0 && (newest.empty() || keil_project::VersionLess(newest, name))) {
            newest = name;
        }
    } while (FindNextFileW(find, &found));
    FindClose(find);
    return newest.empty() ? L"" : folder + L"\\" + Wide(newest);
}

// The device's pack folder: the version the project uses, else the newest one
std::wstring PackFolder(const std::string& pack_id, const std::vector<std::wstring>& roots) {
    std::string vendor;
    std::string name;
    std::string version;
    if (!keil_project::SplitPackId(pack_id, &vendor, &name, &version)) {
        return L"";
    }
    for (const auto& root : roots) {
        std::wstring folder = root + L"\\" + Wide(vendor) + L"\\" + Wide(name);
        if (!version.empty() && IsFolder(folder + L"\\" + Wide(version))) {
            return folder + L"\\" + Wide(version);
        }
    }
    for (const auto& root : roots) {
        std::wstring newest = NewestVersion(root + L"\\" + Wide(vendor) + L"\\" + Wide(name));
        if (!newest.empty()) {
            return newest;
        }
    }
    return L"";
}

struct Located {
    keil_project::Device device;
    bool has_device = false;
    std::wstring folder;     // Where the file dialog opens
    std::wstring algorithm;  // The project's default algorithm, "" if not found
};

Located Locate(HINSTANCE instance, const ProjectContext& project) {
    Located out;
    std::wstring keil = KeilFolder(instance, project);
    std::wstring file = Wide(project.project, CP_ACP);
    if (!file.empty() && !IsFile(file)) {
        for (const wchar_t* extension : {L".uvprojx", L".uvproj"}) {
            if (IsFile(file + extension)) {
                file += extension;
                break;
            }
        }
    }
    std::vector<uint8_t> data;
    if (!file.empty() && IsFile(file) && ReadFile(file, &data)) {
        std::string xml(data.begin(), data.end());
        out.has_device = keil_project::ReadDevice(xml, Utf8(Wide(project.target, CP_ACP)), &out.device);
    }
    std::wstring project_folder = Parent(file);
    std::wstring pack = out.has_device ? PackFolder(out.device.pack_id, PackRoots(keil)) : L"";
    if (out.has_device) {
        for (const auto& candidate : keil_project::Candidates(out.device.algorithm, Utf8(pack), Utf8(keil),
                                                              Utf8(project_folder))) {
            if (IsFile(Wide(candidate))) {
                out.algorithm = Wide(candidate);
                break;
            }
        }
    }
    if (!pack.empty()) {
        out.folder = pack;
    } else if (!keil.empty() && IsFolder(keil + L"\\ARM\\Flash")) {
        out.folder = keil + L"\\ARM\\Flash";
    } else {
        out.folder = project_folder;
    }
    return out;
}

// The .FLM the user picks; "" if cancelled
std::wstring ChooseFile(HWND parent, size_t language, const Located& located) {
    std::wstring filter = Wide(i18n::Get(language, i18n::kAlgorithmFiles));
    filter += L'\0';
    filter += L"*.FLM;*.flm";
    filter += L'\0';
    filter += Wide(i18n::Get(language, i18n::kAllFiles));
    filter += L'\0';
    filter += L"*.*";
    filter += L'\0';
    std::wstring title = Wide(i18n::Get(language, i18n::kChooseAlgorithm));

    std::vector<wchar_t> file(32768, L'\0');
    // The default algorithm chosen; the dialog opens in its folder
    if (!located.algorithm.empty() && located.algorithm.size() < file.size()) {
        std::copy(located.algorithm.begin(), located.algorithm.end(), file.begin());
    }
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = parent;
    ofn.lpstrFilter = filter.c_str();
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = file.data();
    ofn.nMaxFile = static_cast<DWORD>(file.size());
    ofn.lpstrInitialDir = located.folder.empty() ? nullptr : located.folder.c_str();
    ofn.lpstrTitle = title.c_str();
    // µVision's current folder stays
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) {
        return L"";
    }
    return file.data();
}

std::string Hex(uint32_t value) {
    char text[16];
    snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(value));
    return text;
}

// RAM to run the algorithm in: the project's RAM for Algorithm, else the
// device's IRAM (as much as it needs), else a guess. false: none is large enough.
bool ChooseRam(const Located& located, const flm::Algorithm& algorithm, size_t language, uint32_t* start,
               uint32_t* size, std::string* source) {
    const keil_project::Device& d = located.device;
    uint32_t fit = (algorithm.required_ram + 1024 + 1023) / 1024 * 1024;
    bool known = false;
    if (located.has_device && d.has_algorithm_ram) {
        known = true;
        if (d.algorithm_ram_size >= algorithm.required_ram && d.algorithm_ram_start % 4 == 0) {
            *start = d.algorithm_ram_start;
            *size = d.algorithm_ram_size;
            *source = i18n::Get(language, i18n::kRamFromProject);
            return true;
        }
    }
    if (located.has_device && d.has_iram) {
        known = true;
        if (d.iram_size >= algorithm.required_ram && d.iram_start % 4 == 0) {
            *start = d.iram_start;
            *size = d.iram_size < fit ? d.iram_size : fit;
            *source = i18n::Get(language, i18n::kRamFromDevice);
            return true;
        }
    }
    if (known) {
        return false;
    }
    *start = 0x20000000;
    *size = fit;
    *source = i18n::Get(language, i18n::kRamDefault);
    return true;
}

struct PasswordState {
    size_t language;
    bool wrong;
    std::string password;
};

INT_PTR CALLBACK PasswordProc(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
        case WM_INITDIALOG: {
            auto* state = reinterpret_cast<PasswordState*>(lparam);
            SetWindowLongPtrW(dialog, DWLP_USER, lparam);
            SetDlgItemTextW(dialog, IDC_PASSWORD_PROMPT,
                            Wide(i18n::Get(state->language, state->wrong ? i18n::kPasswordWrong
                                                                         : i18n::kPasswordPrompt))
                                .c_str());
            SetDlgItemTextW(dialog, IDOK, Wide(i18n::Get(state->language, i18n::kOk)).c_str());
            SetDlgItemTextW(dialog, IDCANCEL, Wide(i18n::Get(state->language, i18n::kCancel)).c_str());
            SendDlgItemMessageW(dialog, IDC_PASSWORD, EM_LIMITTEXT, 128, 0);
            SetFocus(GetDlgItem(dialog, IDC_PASSWORD));
            return FALSE;  // Focus set
        }
        case WM_COMMAND:
            if (LOWORD(wparam) == IDOK) {
                auto* state = reinterpret_cast<PasswordState*>(GetWindowLongPtrW(dialog, DWLP_USER));
                wchar_t text[256] = {};
                GetDlgItemTextW(dialog, IDC_PASSWORD, text, 256);
                state->password = Utf8(text);
                SecureZeroMemory(text, sizeof(text));
                EndDialog(dialog, IDOK);
                return TRUE;
            }
            if (LOWORD(wparam) == IDCANCEL) {
                EndDialog(dialog, IDCANCEL);
                return TRUE;
            }
            break;
    }
    return FALSE;
}

} // namespace

std::string UploadAlgorithm(HINSTANCE instance, HWND parent, size_t language, const std::string& host,
                            const ProjectContext& project, const std::function<void(const std::string&)>& show) {
    using i18n::Format;
    if (host.empty()) {
        return i18n::Get(language, i18n::kEnterAddress);
    }
    Located located = Locate(instance, project);
    std::wstring path = ChooseFile(parent, language, located);
    if (path.empty()) {
        return "";
    }
    std::string name_utf8 = Utf8(FileName(path));
    std::vector<uint8_t> data;
    if (!ReadFile(path, &data)) {
        return Format(language, i18n::kCannotReadFile, {Utf8(path)});
    }
    flm::Algorithm algorithm;
    std::string error;
    if (!flm::Parse(data, language, &algorithm, &error)) {
        return Format(language, i18n::kNotAnAlgorithm, {name_utf8, error});
    }

    flm_upload::Request request;
    request.host = host;
    std::wstring port = Environment(L"GDBESP32_HTTP_PORT");  // Tests: a fake web server
    if (!port.empty()) {
        request.port = _wtoi(port.c_str());
    }
    request.algorithm = algorithm;
    // As the admin page: the algorithm's own description (the same algorithm
    // uploaded again is recognized), else the file's name
    std::string name = algorithm.device;
    size_t first = name.find_first_not_of(' ');
    size_t last = name.find_last_not_of(' ');
    name = first == std::string::npos ? "" : name.substr(first, last - first + 1);
    if (name.empty()) {
        name = name_utf8.substr(0, name_utf8.rfind('.'));
    }
    request.name = flm::CutUtf8(name, 63);

    std::string summary = Format(language, i18n::kAlgorithmSummary,
                                 {Utf8(path), algorithm.device, Hex(algorithm.start), flm::SizeText(algorithm.size),
                                  flm::DescribeSectors(algorithm), std::to_string(algorithm.page)});
    std::string source;
    if (!ChooseRam(located, algorithm, language, &request.ram_start, &request.ram_size, &source)) {
        return summary + "\n\n" + Format(language, i18n::kRamTooSmall, {std::to_string(algorithm.required_ram)});
    }
    summary += "\n" + Format(language, i18n::kAlgorithmRam,
                             {Hex(request.ram_start), flm::SizeText(request.ram_size), source});
    show(summary + "\n\n" + Format(language, i18n::kStoringAlgorithm, {host}));

    flm_upload::Callbacks callbacks;
    callbacks.ask_password = [&](bool wrong, std::string* password) {
        PasswordState state{language, wrong, ""};
        INT_PTR result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_PASSWORD), parent, PasswordProc,
                                         reinterpret_cast<LPARAM>(&state));
        *password = state.password;
        return result == IDOK;
    };
    callbacks.confirm = [&](const std::string& question) {
        return MessageBoxW(parent, Wide(question).c_str(), L"ESP32 GDB Server", MB_YESNO | MB_ICONQUESTION) == IDYES;
    };
    HCURSOR cursor = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    flm_upload::Result result = flm_upload::Upload(request, language, callbacks, &saved_password);
    SetCursor(cursor);
    return summary + "\n\n" + result.text;
}
