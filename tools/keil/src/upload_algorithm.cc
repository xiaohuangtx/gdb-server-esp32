// The settings dialog's "Upload algorithm": finds the device's pack and the
// project's default algorithm, stores it in the debugger once the user agrees
// (or the .FLM the user picks instead)

#include "upload_algorithm.h"

#include "flm.h"
#include "flm_upload.h"
#include "i18n.h"
#include "keil_project.h"
#include "resource.h"

#include <commdlg.h>

#include <cstdio>
#include <cstdlib>
#include <cwctype>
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
    std::string given;          // What µVision gave for the project (UTF-8)
    std::wstring project_file;  // "" if not found
    keil_project::Device device;
    bool has_device = false;
    std::wstring folder;     // Where the file dialog opens
    std::wstring algorithm;  // The project's default algorithm, "" if not found
};

// Why the project's algorithm is not offered
std::string Missing(const Located& located, size_t language) {
    if (located.project_file.empty()) {
        return i18n::Format(language, i18n::kNoProjectFile, {located.given.empty() ? "-" : located.given});
    }
    if (!located.has_device) {
        return i18n::Format(language, i18n::kNoProjectDevice, {Utf8(located.project_file)});
    }
    if (located.device.algorithm.empty()) {
        return i18n::Get(language, i18n::kNoProjectAlgorithm);
    }
    return i18n::Format(language, i18n::kProjectAlgorithmMissing, {located.device.algorithm});
}

// The only project file in a folder (.uvprojx before .uvproj); "" if none or several
std::wstring OnlyProjectIn(const std::wstring& folder) {
    std::vector<std::wstring> found[2];  // .uvprojx, .uvproj
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW((folder + L"\\*.uvproj*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return L"";
    }
    do {
        std::wstring name = data.cFileName;
        for (auto& c : name) {
            c = towlower(c);
        }
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }
        if (name.size() > 8 && name.compare(name.size() - 8, 8, L".uvprojx") == 0) {
            found[0].push_back(folder + L"\\" + data.cFileName);
        } else if (name.size() > 7 && name.compare(name.size() - 7, 7, L".uvproj") == 0) {
            found[1].push_back(folder + L"\\" + data.cFileName);
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    for (const auto& files : found) {
        if (!files.empty()) {
            return files.size() == 1 ? files[0] : L"";
        }
    }
    return L"";
}

// The project file from what µVision gives (the project's path in some form)
std::wstring ProjectFile(const ProjectContext& project, std::string* given) {
    std::vector<std::string> names;
    for (const std::string* name : {&project.project, &project.project_path}) {
        std::string utf8 = Utf8(Wide(*name, CP_ACP));
        if (!utf8.empty() && (names.empty() || names[0] != utf8)) {
            names.push_back(utf8);
        }
    }
    for (const auto& name : names) {
        *given += (given->empty() ? "" : " | ") + name;
    }
    for (const auto& name : names) {
        for (const auto& candidate : keil_project::ProjectFiles(name)) {
            if (IsFile(Wide(candidate))) {
                return Wide(candidate);
            }
        }
    }
    // Its folder (or µVision's current one, the project's) with one project in it
    std::vector<std::wstring> folders;
    for (const auto& name : names) {
        std::wstring folder = IsFolder(Wide(name)) ? Wide(name) : Parent(Wide(name));
        if (!folder.empty()) {
            folders.push_back(folder);
        }
    }
    wchar_t current[MAX_PATH] = {};
    DWORD n = GetCurrentDirectoryW(MAX_PATH, current);
    if (n > 0 && n < MAX_PATH) {
        folders.push_back(current);
    }
    for (const auto& folder : folders) {
        std::wstring file = IsFolder(folder) ? OnlyProjectIn(folder) : L"";
        if (!file.empty()) {
            return file;
        }
    }
    return L"";
}

Located Locate(HINSTANCE instance, const ProjectContext& project) {
    Located out;
    std::wstring keil = KeilFolder(instance, project);
    std::wstring file = ProjectFile(project, &out.given);
    out.project_file = file;
    std::vector<uint8_t> data;
    if (!file.empty() && ReadFile(file, &data)) {
        std::string xml(data.begin(), data.end());
        out.has_device = keil_project::ReadDevice(xml, Utf8(Wide(project.target, CP_ACP)), &out.device);
    }
    // No algorithm in the project file: the debug drivers' in the options file beside it
    size_t dot = file.find_last_of(L'.');
    size_t slash = file.find_last_of(L"\\/");
    if (out.has_device && out.device.algorithm.empty() && dot != std::wstring::npos &&
        (slash == std::wstring::npos || dot > slash)) {
        for (const wchar_t* extension : {L".uvoptx", L".uvopt"}) {
            if (ReadFile(file.substr(0, dot) + extension, &data)) {
                std::string xml(data.begin(), data.end());
                if (keil_project::ReadOptionsAlgorithm(xml, out.device.target, &out.device)) {
                    break;
                }
            }
        }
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

// An algorithm file read, checked and given its RAM
struct Prepared {
    std::wstring path;
    flm_upload::Request request;
    std::string summary;  // What it is, the RAM it runs in
    std::string error;    // Why it cannot be stored; "" if it can
};

Prepared Prepare(const std::wstring& path, const Located& located, size_t language) {
    using i18n::Format;
    Prepared out;
    out.path = path;
    std::string name_utf8 = Utf8(FileName(path));
    std::vector<uint8_t> data;
    if (!ReadFile(path, &data)) {
        out.error = Format(language, i18n::kCannotReadFile, {Utf8(path)});
        return out;
    }
    flm::Algorithm algorithm;
    std::string error;
    if (!flm::Parse(data, language, &algorithm, &error)) {
        out.error = Format(language, i18n::kNotAnAlgorithm, {name_utf8, error});
        return out;
    }

    flm_upload::Request& request = out.request;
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

    out.summary = Format(language, i18n::kAlgorithmSummary,
                         {Utf8(path), algorithm.device, Hex(algorithm.start), flm::SizeText(algorithm.size),
                          flm::DescribeSectors(algorithm), std::to_string(algorithm.page)});
    std::string source;
    if (!ChooseRam(located, algorithm, language, &request.ram_start, &request.ram_size, &source)) {
        out.error = out.summary + "\n\n" +
                    Format(language, i18n::kRamTooSmall, {std::to_string(algorithm.required_ram)});
        return out;
    }
    out.summary += "\n" + Format(language, i18n::kAlgorithmRam,
                                 {Hex(request.ram_start), flm::SizeText(request.ram_size), source});
    return out;
}

struct ConfirmState {
    size_t language;
    std::string text;
    bool usable;
};

// Edit controls want CRLF
std::wstring WindowsLines(const std::string& text) {
    std::wstring out;
    for (wchar_t c : Wide(text)) {
        if (c == L'\n') {
            out += L'\r';
        }
        out += c;
    }
    return out;
}

INT_PTR CALLBACK ConfirmProc(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
        case WM_INITDIALOG: {
            auto* state = reinterpret_cast<ConfirmState*>(lparam);
            SetDlgItemTextW(dialog, IDC_ALGORITHM_TEXT, WindowsLines(state->text).c_str());
            SetDlgItemTextW(dialog, IDC_OTHER_FILE, Wide(i18n::Get(state->language, i18n::kOtherFile)).c_str());
            SetDlgItemTextW(dialog, IDOK, Wide(i18n::Get(state->language, i18n::kStore)).c_str());
            SetDlgItemTextW(dialog, IDCANCEL, Wide(i18n::Get(state->language, i18n::kCancel)).c_str());
            HWND focus = GetDlgItem(dialog, state->usable ? IDOK : IDC_OTHER_FILE);
            if (!state->usable) {  // Only another file, or nothing
                EnableWindow(GetDlgItem(dialog, IDOK), FALSE);
                SendMessageW(dialog, DM_SETDEFID, IDC_OTHER_FILE, 0);
                SendMessageW(GetDlgItem(dialog, IDOK), BM_SETSTYLE, BS_PUSHBUTTON, TRUE);
                SendMessageW(GetDlgItem(dialog, IDC_OTHER_FILE), BM_SETSTYLE, BS_DEFPUSHBUTTON, TRUE);
            }
            SetFocus(focus);
            return FALSE;  // Focus set
        }
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
                case IDOK:
                case IDC_OTHER_FILE:
                case IDCANCEL:
                    EndDialog(dialog, LOWORD(wparam));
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
    Prepared prepared;
    bool chosen = false;  // The user agreed to the project's algorithm or picked a file
    if (!located.algorithm.empty()) {
        // The project's algorithm: stored once the user agrees; another file
        // picked instead (cancelling the file dialog comes back here)
        Prepared offered = Prepare(located.algorithm, located, language);
        ConfirmState state{language, "", offered.error.empty()};
        state.text = state.usable ? Format(language, i18n::kStoreProjectAlgorithm, {host}) + "\n\n" + offered.summary
                                  : std::string(i18n::Get(language, i18n::kProjectAlgorithmUnusable)) + "\n\n" +
                                        offered.error;
        while (!chosen) {
            INT_PTR answer = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_ALGORITHM), parent, ConfirmProc,
                                             reinterpret_cast<LPARAM>(&state));
            if (answer == IDOK && state.usable) {
                prepared = offered;
                chosen = true;
            } else if (answer == IDC_OTHER_FILE) {
                std::wstring path = ChooseFile(parent, language, located);
                if (!path.empty()) {
                    prepared = Prepare(path, located, language);
                    chosen = true;
                }
            } else {
                return "";
            }
        }
    } else {
        show(Missing(located, language));  // Stays when the file dialog is cancelled
        std::wstring path = ChooseFile(parent, language, located);
        if (path.empty()) {
            return "";
        }
        prepared = Prepare(path, located, language);
    }
    if (!prepared.error.empty()) {
        return prepared.error;
    }

    flm_upload::Request& request = prepared.request;
    request.host = host;
    show(prepared.summary + "\n\n" + Format(language, i18n::kStoringAlgorithm, {host}));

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
    return prepared.summary + "\n\n" + result.text;
}
