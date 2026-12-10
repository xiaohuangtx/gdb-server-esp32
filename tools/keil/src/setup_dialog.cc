#include "setup_dialog.h"
#include "gdb_client.h"
#include "i18n.h"
#include "mdns.h"
#include "resource.h"

#include <string>
#include <thread>
#include <vector>

namespace {

constexpr UINT kScanDone = WM_APP + 1;      // lParam: std::vector<mdns::Device>*
constexpr int kScanMs = 2000;

// The dialog shows the language chosen in it (saved for the user, see i18n),
// whatever µVision's code page
struct DialogState {
    HINSTANCE instance;
    ProjectContext project;
    DriverConfig* config;
    std::vector<mdns::Device> devices;  // Found by the last scan, as listed
    std::thread scan;
    size_t language = 0;        // i18n language index
    bool info_is_hint = false;  // The info box shows the hint, retranslated on a switch
};

const char* Tr(const DialogState* state, i18n::Text text) {
    return i18n::Get(state->language, text);
}

std::wstring Wide(const std::string& text) {
    int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    if (n > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &out[0], n);
    }
    return out;
}

std::string DeviceName(const mdns::Device& device) {
    return device.host.empty() ? device.address : device.host;
}

std::string GetText(HWND dialog, int id) {
    char text[512] = {};
    GetDlgItemTextA(dialog, id, text, sizeof(text));
    std::string s(text);
    // No spaces: the settings are one argument string
    size_t begin = s.find_first_not_of(" \t");
    size_t end = s.find_last_not_of(" \t");
    return begin == std::string::npos ? std::string() : s.substr(begin, end - begin + 1);
}

void SetInfo(HWND dialog, const std::string& text) {
    auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (state != nullptr) {
        state->info_is_hint = false;
    }
    // The edit control wants CR LF
    std::string out;
    for (char c : text) {
        if (c == '\n') {
            out += "\r\n";
        } else if (c != '\r') {
            out += c;
        }
    }
    SetDlgItemTextW(dialog, IDC_INFO, Wide(out).c_str());
}

void ShowHint(HWND dialog, DialogState* state) {
    SetInfo(dialog, Tr(state, i18n::kTestHint));
    state->info_is_hint = true;
}

// Labels of the dialog in the chosen language
void ApplyLanguage(HWND dialog, DialogState* state) {
    static const struct {
        int control;
        i18n::Text text;
    } kLabels[] = {
        {IDC_DEBUGGER_GROUP, i18n::kDebuggerGroup},
        {IDC_ADDRESS_LABEL, i18n::kAddressLabel},
        {IDC_SCAN, i18n::kScan},
        {IDC_TEST, i18n::kTest},
        {IDC_PORT_LABEL, i18n::kPortLabel},
        {IDC_SCAN_HINT, i18n::kScanHint},
        {IDC_RESET, i18n::kResetOnStart},
        {IDC_RTT_PRINTF, i18n::kRttPrintf},
        {IDC_RTT_PORT_LABEL, i18n::kPortLabel},
        {IDC_FLASH_GROUP, i18n::kFlashGroup},
        {IDC_ERASE_ALL, i18n::kEraseAll},
        {IDC_PROGRAM, i18n::kProgram},
        {IDC_VERIFY, i18n::kVerify},
        {IDC_RESET_RUN, i18n::kResetRun},
        {IDC_FLASH_NOTE, i18n::kFlashNote},
        {IDC_UPLOAD_FLM, i18n::kUploadAlgorithm},
        {IDC_LANGUAGE_LABEL, i18n::kLanguageLabel},
        {IDOK, i18n::kOk},
        {IDCANCEL, i18n::kCancel},
    };
    for (const auto& label : kLabels) {
        SetDlgItemTextW(dialog, label.control, Wide(Tr(state, label.text)).c_str());
    }
    if (state->info_is_hint) {
        ShowHint(dialog, state);
    }
}

// Asks the debugger what it is connected to, on a watch connection: the
// target is not halted (a debug session elsewhere is not disturbed)
std::string TestConnection(const std::string& host, int port, size_t language) {
    using i18n::Format;
    if (host.empty()) {
        return i18n::Get(language, i18n::kEnterAddress);
    }
    std::string address = host + ":" + std::to_string(port);
    GdbClient client;
    std::string error;
    if (!client.Connect(host, port, 4000, &error)) {
        return Format(language, i18n::kCannotConnect, {address, error});
    }
    std::string features;
    if (!client.Handshake(true, &features)) {
        return Format(language, i18n::kNotGdbServer, {host});
    }
    if (features.find("gdbs-watch+") == std::string::npos) {
        return i18n::Get(language, i18n::kNoExtensions);
    }
    std::string output;
    client.SetOutputHandler([&output](const std::string& text) { output += text; });
    std::string reply;
    if (!client.Command("qRcmd," + GdbClient::HexEncode(std::string("info")), &reply) || reply != "OK") {
        return Format(language, i18n::kMonitorInfoFailed, {reply.empty() ? std::string() : " (" + reply + ")"});
    }
    return Format(language, i18n::kConnected, {address}) + "\n\n" + output;
}

// Searches in the background; the result arrives as kScanDone
void StartScan(HWND dialog, DialogState* state) {
    if (state->scan.joinable()) {
        return;
    }
    EnableWindow(GetDlgItem(dialog, IDC_SCAN), FALSE);
    SetInfo(dialog, Tr(state, i18n::kScanning));
    state->scan = std::thread([dialog]() {
        auto* devices = new std::vector<mdns::Device>(mdns::Browse(mdns::kGdbService, kScanMs));
        if (!PostMessageA(dialog, kScanDone, 0, reinterpret_cast<LPARAM>(devices))) {
            delete devices;  // The dialog is gone
        }
    });
}

// The chosen debugger's port; its address the combo box puts in the field itself
void SetPort(HWND dialog, DialogState* state, size_t index) {
    if (index < state->devices.size()) {
        int port = state->devices[index].port;
        SetDlgItemInt(dialog, IDC_PORT, static_cast<UINT>(port ? port : 3333), FALSE);
    }
}

void ShowScanResult(HWND dialog, DialogState* state, std::vector<mdns::Device>* found) {
    state->scan.join();
    state->devices = std::move(*found);
    delete found;
    EnableWindow(GetDlgItem(dialog, IDC_SCAN), TRUE);

    HWND combo = GetDlgItem(dialog, IDC_HOST);
    std::string text = GetText(dialog, IDC_HOST);
    SendMessageA(combo, CB_RESETCONTENT, 0, 0);  // Also clears the text
    std::string info;
    for (const auto& device : state->devices) {
        // The item's text is what the field gets when it is chosen: the address
        // alone (the list draws the IP beside it, see DrawDeviceItem)
        SendMessageA(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(DeviceName(device).c_str()));
        info += DeviceName(device) + "  " + device.address + ":" + std::to_string(device.port ? device.port : 3333);
        if (!device.instance.empty()) {
            info += "  \"" + device.instance + "\"";
        }
        info += "\n";
    }
    SetDlgItemTextA(dialog, IDC_HOST, text.c_str());
    if (state->devices.empty()) {
        SetInfo(dialog, Tr(state, i18n::kNoDebugger));
        return;
    }
    std::string heading = state->devices.size() == 1
                            ? Tr(state, i18n::kFoundOne)
                            : i18n::Format(state->language, i18n::kFoundMany, {std::to_string(state->devices.size())});
    SetInfo(dialog, heading + "\n" + info);
    if (text.empty() && state->devices.size() == 1) {
        SendMessageA(combo, CB_SETCURSEL, 0, 0);  // Puts its text into the field
        SetPort(dialog, state, 0);
    } else {
        SetFocus(combo);
        SendMessageA(combo, CB_SHOWDROPDOWN, TRUE, 0);
    }
}

// List entry: the address, then the IP (and the instance name) in grey
void DrawDeviceItem(HWND dialog, const DRAWITEMSTRUCT* item) {
    if (item->itemID == static_cast<UINT>(-1)) {
        return;
    }
    auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    HDC dc = item->hDC;
    RECT rect = item->rcItem;
    bool selected = (item->itemState & ODS_SELECTED) != 0;
    FillRect(dc, &rect, GetSysColorBrush(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW));
    SetBkMode(dc, TRANSPARENT);

    char name[256] = {};
    SendMessageA(item->hwndItem, CB_GETLBTEXT, item->itemID, reinterpret_cast<LPARAM>(name));
    RECT text = rect;
    text.left += 3;
    SetTextColor(dc, GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
    DrawTextA(dc, name, -1, &text, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);

    if (state != nullptr && item->itemID < state->devices.size()) {
        const mdns::Device& device = state->devices[item->itemID];
        std::string details;
        if (!device.address.empty() && device.address != name) {
            details = device.address;
        }
        // The instance name only when it says more than the host name
        if (!device.instance.empty() && _stricmp((device.instance + ".local").c_str(), device.host.c_str()) != 0) {
            details += (details.empty() ? "" : "   ") + device.instance;
        }
        RECT measure = text;
        DrawTextA(dc, name, -1, &measure, DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
        text.left = measure.right + 12;
        SetTextColor(dc, GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_GRAYTEXT));
        DrawTextA(dc, details.c_str(), -1, &text, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
    if (item->itemState & ODS_FOCUS) {
        DrawFocusRect(dc, &rect);
    }
}

void MeasureDeviceItem(HWND dialog, MEASUREITEMSTRUCT* item) {
    HDC dc = GetDC(dialog);
    HGDIOBJ old = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageA(dialog, WM_GETFONT, 0, 0)));
    TEXTMETRICA metrics;
    GetTextMetricsA(dc, &metrics);
    SelectObject(dc, old);
    ReleaseDC(dialog, dc);
    item->itemHeight = static_cast<UINT>(metrics.tmHeight + 4);
}

// The RTT port only matters with the RTT output on
void UpdateRttPort(HWND dialog) {
    bool on = IsDlgButtonChecked(dialog, IDC_RTT_PRINTF) == BST_CHECKED;
    EnableWindow(GetDlgItem(dialog, IDC_RTT_PORT_LABEL), on);
    EnableWindow(GetDlgItem(dialog, IDC_RTT_PORT), on);
}

void Load(HWND dialog, const DriverConfig& config) {
    SetDlgItemTextA(dialog, IDC_HOST, config.host.c_str());
    SetDlgItemInt(dialog, IDC_PORT, static_cast<UINT>(config.port), FALSE);
    CheckDlgButton(dialog, IDC_RESET, config.reset_after_connect ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_RTT_PRINTF, config.rtt_printf ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemInt(dialog, IDC_RTT_PORT, static_cast<UINT>(config.rtt_port), FALSE);
    UpdateRttPort(dialog);
    CheckDlgButton(dialog, IDC_ERASE_ALL, config.erase_all ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_PROGRAM, config.program ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_VERIFY, config.verify ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_RESET_RUN, config.reset_run ? BST_CHECKED : BST_UNCHECKED);
    SendDlgItemMessageA(dialog, IDC_HOST, CB_LIMITTEXT, 200, 0);
    SendDlgItemMessageA(dialog, IDC_PORT, EM_LIMITTEXT, 5, 0);
    SendDlgItemMessageA(dialog, IDC_RTT_PORT, EM_LIMITTEXT, 5, 0);
}

void LoadLanguage(HWND dialog, DialogState* state) {
    HWND combo = GetDlgItem(dialog, IDC_LANGUAGE);
    for (size_t i = 0; i < i18n::LanguageCount(); i++) {
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(i18n::LanguageName(i)));
    }
    state->language = i18n::LoadSaved();
    SendMessageW(combo, CB_SETCURSEL, state->language, 0);
    ApplyLanguage(dialog, state);
}

void ShowError(HWND dialog, const char* text) {
    MessageBoxW(dialog, Wide(text).c_str(), L"ESP32 GDB Server", MB_OK | MB_ICONHAND);
}

bool Save(HWND dialog, const DialogState* state, DriverConfig* config) {
    std::string host = GetText(dialog, IDC_HOST);
    if (host.find_first_of(" \t\"") != std::string::npos) {
        ShowError(dialog, Tr(state, i18n::kBadAddress));
        return false;
    }
    BOOL ok = FALSE;
    UINT port = GetDlgItemInt(dialog, IDC_PORT, &ok, FALSE);
    if (!ok || port == 0 || port > 65535) {
        ShowError(dialog, Tr(state, i18n::kBadPort));
        return false;
    }
    bool rtt_printf = IsDlgButtonChecked(dialog, IDC_RTT_PRINTF) == BST_CHECKED;
    UINT rtt_port = GetDlgItemInt(dialog, IDC_RTT_PORT, &ok, FALSE);
    if (!ok || rtt_port == 0 || rtt_port > 65535) {
        if (rtt_printf) {
            ShowError(dialog, Tr(state, i18n::kBadPort));
            SetFocus(GetDlgItem(dialog, IDC_RTT_PORT));
            return false;
        }
        rtt_port = static_cast<UINT>(config->rtt_port);  // Not used: keep what it was
    }
    config->host = host;
    config->port = static_cast<int>(port);
    config->reset_after_connect = IsDlgButtonChecked(dialog, IDC_RESET) == BST_CHECKED;
    config->rtt_printf = rtt_printf;
    config->rtt_port = static_cast<int>(rtt_port);
    config->erase_all = IsDlgButtonChecked(dialog, IDC_ERASE_ALL) == BST_CHECKED;
    config->program = IsDlgButtonChecked(dialog, IDC_PROGRAM) == BST_CHECKED;
    config->verify = IsDlgButtonChecked(dialog, IDC_VERIFY) == BST_CHECKED;
    config->reset_run = IsDlgButtonChecked(dialog, IDC_RESET_RUN) == BST_CHECKED;
    return true;
}

INT_PTR CALLBACK DialogProc(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
        case WM_INITDIALOG: {
            auto* state = reinterpret_cast<DialogState*>(lparam);
            SetWindowLongPtrW(dialog, DWLP_USER, lparam);
            Load(dialog, *state->config);
            LoadLanguage(dialog, state);
            ShowHint(dialog, state);
            if (state->config->host.empty()) {
                StartScan(dialog, state);
            }
            return TRUE;
        }
        case kScanDone: {
            auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
            ShowScanResult(dialog, state, reinterpret_cast<std::vector<mdns::Device>*>(lparam));
            return TRUE;
        }
        case WM_MEASUREITEM:
            if (wparam == IDC_HOST) {
                MeasureDeviceItem(dialog, reinterpret_cast<MEASUREITEMSTRUCT*>(lparam));
                return TRUE;
            }
            break;
        case WM_DRAWITEM:
            if (wparam == IDC_HOST) {
                DrawDeviceItem(dialog, reinterpret_cast<const DRAWITEMSTRUCT*>(lparam));
                return TRUE;
            }
            break;
        case WM_COMMAND: {
            auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
            switch (LOWORD(wparam)) {
                case IDC_SCAN:
                    StartScan(dialog, state);
                    return TRUE;
                case IDC_RTT_PRINTF:
                    UpdateRttPort(dialog);
                    return TRUE;
                case IDC_HOST:
                    if (HIWORD(wparam) == CBN_SELCHANGE) {
                        LRESULT index = SendDlgItemMessageA(dialog, IDC_HOST, CB_GETCURSEL, 0, 0);
                        if (index != CB_ERR) {
                            SetPort(dialog, state, static_cast<size_t>(index));
                        }
                    }
                    break;
                case IDC_LANGUAGE:
                    if (HIWORD(wparam) == CBN_SELCHANGE) {
                        LRESULT index = SendDlgItemMessageW(dialog, IDC_LANGUAGE, CB_GETCURSEL, 0, 0);
                        if (index != CB_ERR && static_cast<size_t>(index) != state->language) {
                            state->language = static_cast<size_t>(index);
                            i18n::Save(state->language);
                            i18n::UseSaved();  // The driver's messages too
                            ApplyLanguage(dialog, state);
                        }
                    }
                    return TRUE;
                case IDC_TEST: {
                    BOOL ok = FALSE;
                    UINT port = GetDlgItemInt(dialog, IDC_PORT, &ok, FALSE);
                    SetInfo(dialog, Tr(state, i18n::kConnecting));
                    UpdateWindow(GetDlgItem(dialog, IDC_INFO));
                    HCURSOR cursor = SetCursor(LoadCursor(nullptr, IDC_WAIT));
                    std::string result = TestConnection(GetText(dialog, IDC_HOST), ok ? static_cast<int>(port) : 3333,
                                                state->language);
                    SetCursor(cursor);
                    SetInfo(dialog, result);
                    return TRUE;
                }
                case IDC_UPLOAD_FLM: {
                    std::string result = UploadAlgorithm(
                        state->instance, dialog, state->language, GetText(dialog, IDC_HOST), state->project,
                        [dialog](const std::string& text) {
                            SetInfo(dialog, text);
                            UpdateWindow(GetDlgItem(dialog, IDC_INFO));
                        });
                    if (!result.empty()) {
                        SetInfo(dialog, result);
                    }
                    return TRUE;
                }
                case IDOK:
                    if (Save(dialog, state, state->config)) {
                        EndDialog(dialog, IDOK);
                    }
                    return TRUE;
                case IDCANCEL:
                    EndDialog(dialog, IDCANCEL);
                    return TRUE;
            }
            break;
        }
    }
    return FALSE;
}

} // namespace

bool ShowSetupDialog(HINSTANCE instance, HWND parent, DriverConfig* config, const ProjectContext& project) {
    DriverConfig edited = *config;
    DialogState state;
    state.instance = instance;
    state.project = project;
    state.config = &edited;
    // Unicode, for the Chinese labels on any system code page
    INT_PTR result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_SETUP), parent, DialogProc,
                                     reinterpret_cast<LPARAM>(&state));
    if (state.scan.joinable()) {
        state.scan.join();  // Closed while scanning: its result is dropped
    }
    if (result != IDOK) {
        return false;
    }
    *config = edited;
    return true;
}
