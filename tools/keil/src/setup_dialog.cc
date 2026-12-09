#include "setup_dialog.h"
#include "gdb_client.h"
#include "mdns.h"
#include "resource.h"

#include <string>
#include <thread>
#include <vector>

namespace {

constexpr UINT kScanDone = WM_APP + 1;      // lParam: std::vector<mdns::Device>*
constexpr int kScanMs = 2000;

struct DialogState {
    DriverConfig* config;
    std::vector<mdns::Device> devices;  // Found by the last scan, as listed
    std::thread scan;
};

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
    // The edit control wants CR LF
    std::string out;
    for (char c : text) {
        if (c == '\n') {
            out += "\r\n";
        } else if (c != '\r') {
            out += c;
        }
    }
    SetDlgItemTextA(dialog, IDC_INFO, out.c_str());
}

// Asks the debugger what it is connected to, on a watch connection: the
// target is not halted (a debug session elsewhere is not disturbed)
std::string TestConnection(const std::string& host, int port) {
    if (host.empty()) {
        return "Enter the address of the debugger.";
    }
    GdbClient client;
    std::string error;
    if (!client.Connect(host, port, 4000, &error)) {
        return "Cannot connect to " + host + ":" + std::to_string(port) + ": " + error;
    }
    std::string features;
    if (!client.Handshake(true, &features)) {
        return "Connected, but " + host + " does not answer as a GDB server.";
    }
    if (features.find("gdbs-watch+") == std::string::npos) {
        return "Connected to a GDB server without the ESP32 debugger's extensions "
               "(older firmware?): memory cannot be read while the target runs.";
    }
    std::string output;
    client.SetOutputHandler([&output](const std::string& text) { output += text; });
    std::string reply;
    if (!client.Command("qRcmd," + GdbClient::HexEncode(std::string("info")), &reply) || reply != "OK") {
        return "Connected, but \"monitor info\" failed" + (reply.empty() ? std::string() : " (" + reply + ")") + ".";
    }
    return "Connected to " + host + ":" + std::to_string(port) + "\n\n" + output;
}

// Searches in the background; the result arrives as kScanDone
void StartScan(HWND dialog, DialogState* state) {
    if (state->scan.joinable()) {
        return;
    }
    EnableWindow(GetDlgItem(dialog, IDC_SCAN), FALSE);
    SetInfo(dialog, "Scanning the network for debuggers ...");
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
        SetInfo(dialog, "No debugger answered.\n"
                        "The PC and the debugger must be in the same network (multicast is not routed). "
                        "Otherwise enter the debugger's IP address.");
        return;
    }
    SetInfo(dialog, "Found " + std::to_string(state->devices.size()) +
                        (state->devices.size() == 1 ? " debugger" : " debuggers") +
                        " (choose one in the Address list):\n" + info);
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
    auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrA(dialog, DWLP_USER));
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

void Load(HWND dialog, const DriverConfig& config) {
    SetDlgItemTextA(dialog, IDC_HOST, config.host.c_str());
    SetDlgItemInt(dialog, IDC_PORT, static_cast<UINT>(config.port), FALSE);
    CheckDlgButton(dialog, IDC_RESET, config.reset_after_connect ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_ERASE_ALL, config.erase_all ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_PROGRAM, config.program ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_VERIFY, config.verify ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_RESET_RUN, config.reset_run ? BST_CHECKED : BST_UNCHECKED);
    SendDlgItemMessageA(dialog, IDC_HOST, CB_LIMITTEXT, 200, 0);
    SendDlgItemMessageA(dialog, IDC_PORT, EM_LIMITTEXT, 5, 0);
}

bool Save(HWND dialog, DriverConfig* config) {
    std::string host = GetText(dialog, IDC_HOST);
    if (host.find_first_of(" \t\"") != std::string::npos) {
        MessageBoxA(dialog, "The address must not contain spaces or quotes.", "ESP32 GDB Server", MB_OK | MB_ICONHAND);
        return false;
    }
    BOOL ok = FALSE;
    UINT port = GetDlgItemInt(dialog, IDC_PORT, &ok, FALSE);
    if (!ok || port == 0 || port > 65535) {
        MessageBoxA(dialog, "The port must be between 1 and 65535.", "ESP32 GDB Server", MB_OK | MB_ICONHAND);
        return false;
    }
    config->host = host;
    config->port = static_cast<int>(port);
    config->reset_after_connect = IsDlgButtonChecked(dialog, IDC_RESET) == BST_CHECKED;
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
            SetWindowLongPtrA(dialog, DWLP_USER, lparam);
            Load(dialog, *state->config);
            SetInfo(dialog, "Test: shows the debugger's state and the target it is connected to, "
                            "without halting the target.");
            if (state->config->host.empty()) {
                StartScan(dialog, state);
            }
            return TRUE;
        }
        case kScanDone: {
            auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrA(dialog, DWLP_USER));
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
            auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrA(dialog, DWLP_USER));
            switch (LOWORD(wparam)) {
                case IDC_SCAN:
                    StartScan(dialog, state);
                    return TRUE;
                case IDC_HOST:
                    if (HIWORD(wparam) == CBN_SELCHANGE) {
                        LRESULT index = SendDlgItemMessageA(dialog, IDC_HOST, CB_GETCURSEL, 0, 0);
                        if (index != CB_ERR) {
                            SetPort(dialog, state, static_cast<size_t>(index));
                        }
                    }
                    break;
                case IDC_TEST: {
                    BOOL ok = FALSE;
                    UINT port = GetDlgItemInt(dialog, IDC_PORT, &ok, FALSE);
                    SetInfo(dialog, "Connecting ...");
                    UpdateWindow(GetDlgItem(dialog, IDC_INFO));
                    HCURSOR cursor = SetCursor(LoadCursor(nullptr, IDC_WAIT));
                    std::string result = TestConnection(GetText(dialog, IDC_HOST), ok ? static_cast<int>(port) : 3333);
                    SetCursor(cursor);
                    SetInfo(dialog, result);
                    return TRUE;
                }
                case IDOK:
                    if (Save(dialog, state->config)) {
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

bool ShowSetupDialog(HINSTANCE instance, HWND parent, DriverConfig* config) {
    DriverConfig edited = *config;
    DialogState state;
    state.config = &edited;
    INT_PTR result = DialogBoxParamA(instance, MAKEINTRESOURCEA(IDD_SETUP), parent, DialogProc,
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
