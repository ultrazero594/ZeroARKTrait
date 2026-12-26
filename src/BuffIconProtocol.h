#pragma once
#include <string>
namespace BuffIconProtocol {
inline bool NormalizeKey(const std::wstring& in, std::wstring& out) {
    if (in.size() < 2 || in.size() > 3 || (in[0] != L'F' && in[0] != L'f')) return false;
    if (in[1] < L'1' || in[1] > L'9') return false;
    int n = in[1] - L'0';
    if (in.size() == 3) { if (in[2] < L'0' || in[2] > L'9') return false; n = n * 10 + in[2] - L'0'; }
    if (n > 12) return false;
    out = L"F" + std::to_wstring(n); return true;
}
enum class KeyResult { Empty, Valid, Invalid };
inline KeyResult UpdateKey(const std::wstring& configured, std::wstring& current, bool& emit) {
    if (configured.empty()) { emit = false; return KeyResult::Empty; }
    std::wstring normalized;
    if (!NormalizeKey(configured, normalized)) return KeyResult::Invalid;
    current = normalized; emit = true; return KeyResult::Valid;
}
inline std::wstring SafeValue(std::wstring s) {
    for (auto& c : s) if (c == L'|' || c == L'\r' || c == L'\n') c = L' ';
    return s;
}
inline bool HasText(const std::wstring& value) {
    return !value.empty() && value.compare(0, 5, L"[msg:") != 0;
}
inline std::wstring NameWithKey(std::wstring name, const std::wstring& key) {
    std::wstring normalized;
    const bool valid = NormalizeKey(key, normalized);
    if (!valid) {
        const std::wstring suffix = L" ({key})";
        size_t p;
        while ((p = name.find(suffix)) != std::wstring::npos) name.erase(p, suffix.size());
    }
    size_t p = 0;
    while ((p = name.find(L"{key}", p)) != std::wstring::npos) {
        const std::wstring replacement = valid ? normalized : L"";
        name.replace(p, 5, replacement); p += replacement.size();
    }
    return name;
}
inline std::wstring WheelSegment(const std::wstring& name, const std::wstring& key) {
    if (!HasText(name)) return L"";
    return L"||WHEEL|" + SafeValue(NameWithKey(name, key));
}
inline std::wstring Segments(const std::wstring& key, bool visible, const std::wstring& name, const std::wstring& tip) {
    std::wstring out;
    if (!key.empty()) out += L"||KEY|" + key;
    out += L"||HUDICON|" + std::wstring(visible ? L"1" : L"0");
    if (HasText(name)) out += L"||HUDNAME|" + SafeValue(NameWithKey(name, key));
    if (HasText(tip)) out += L"||HUDTIP|" + SafeValue(tip);
    return out;
}
}
