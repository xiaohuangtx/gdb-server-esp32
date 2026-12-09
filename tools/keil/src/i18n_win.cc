// The Windows side of i18n: the saved choice and µVision's code page

#include "i18n.h"

#include <windows.h>

namespace i18n {
namespace {

constexpr wchar_t kSettingsKey[] = L"Software\\GdbEsp32";
constexpr wchar_t kLanguageValue[] = L"Language";

std::wstring Wide(const std::string& text) {
    int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &out[0], n);
    }
    return out;
}

// text (UTF-8) in the system code page; false if a character has no place in it
bool ToCodePage(const std::string& text, std::string* out) {
    std::wstring wide = Wide(text);
    UINT page = GetACP();
    BOOL lost = FALSE;
    // UTF-8 (and other code pages that hold everything) refuse the lost flag
    BOOL* check = page == CP_UTF8 ? nullptr : &lost;
    DWORD flags = page == CP_UTF8 ? 0 : WC_NO_BEST_FIT_CHARS;
    int n = WideCharToMultiByte(page, flags, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, check);
    out->assign(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) {
        WideCharToMultiByte(page, flags, wide.data(), static_cast<int>(wide.size()), &(*out)[0], n, nullptr, check);
    }
    return !lost && (n > 0 || wide.empty());
}

bool FitsCodePage(size_t language) {
    std::string unused;
    for (int text = 0; text < kTextCount; text++) {
        if (!ToCodePage(Get(language, static_cast<Text>(text)), &unused)) {
            return false;
        }
    }
    return true;
}

} // namespace

size_t LoadSaved() {
    wchar_t value[16] = {};
    DWORD size = sizeof(value) - sizeof(wchar_t);
    DWORD type = 0;
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return 0;
    }
    std::string code;
    if (RegQueryValueExW(key, kLanguageValue, nullptr, &type, reinterpret_cast<BYTE*>(value), &size) ==
            ERROR_SUCCESS &&
        type == REG_SZ) {
        for (const wchar_t* c = value; *c != L'\0'; c++) {
            code += static_cast<char>(*c < 0x80 ? *c : '?');  // Codes are ASCII
        }
    }
    RegCloseKey(key);
    return FindLanguage(code);
}

void Save(size_t language) {
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS) {
        return;
    }
    std::wstring value = Wide(LanguageCode(language));
    RegSetValueExW(key, kLanguageValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                   static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
}

void UseSaved() {
    size_t language = LoadSaved();
    SetCurrent(FitsCodePage(language) ? language : 0);
}

std::string ToAnsi(const std::string& text) {
    std::string out;
    ToCodePage(text, &out);  // What does not fit becomes '?'
    return out;
}

} // namespace i18n
