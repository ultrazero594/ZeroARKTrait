#pragma once
#include <string>
namespace UiNetExecSnapshot {
inline bool Capture(const wchar_t* data, int length, bool fieldsValid, std::wstring& out) {
 out.clear();
 if (!fieldsValid || !data || length < 1 || length > 256) return false;
 out.assign(data, static_cast<std::size_t>(length));
 if (out.find(L'\0') != std::wstring::npos) { out.clear(); return false; }
 return true;
}
}