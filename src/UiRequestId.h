#pragma once
#include <string>
namespace UiRequestId {
template <typename Char> inline bool Allowed(Char c) {
 return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
}
template <typename Char> inline int InvalidOffset(const std::basic_string<Char>& s) {
 for (size_t i=0; i<s.size(); ++i) if (!Allowed(s[i])) return static_cast<int>(i);
 return -1;
}
template <typename Char> inline bool Valid(const std::basic_string<Char>& s) {
 if (s.size() != 32) return false;
 for (Char c : s) if (!Allowed(c)) return false;
 return true;
}
}