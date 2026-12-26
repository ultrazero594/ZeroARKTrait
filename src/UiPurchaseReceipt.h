#pragma once
#include <atomic>
#include <string>
namespace UiPurchaseReceipt {
inline const wchar_t* Key(const std::wstring& state) {
 if (state==L"DELIVERED") return L"PurchaseChatDelivered";
 if (state==L"REFUNDED") return L"PurchaseChatRefunded";
 if (state==L"REJECTED") return L"PurchaseChatRejected";
 if (state==L"REVIEW" || state==L"LEGACY_REVIEW") return L"PurchaseChatReview";
 return nullptr;
}
inline std::wstring SafeValue(std::wstring value) {
 for (auto& c : value) {
  if(c<32 || c==127) c=L' '; else if(c==L'<') c=L'＜'; else if(c==L'>') c=L'＞';
  else if(c==L'{') c=L'｛'; else if(c==L'}') c=L'｝';
 }
 return value;
}
inline bool Claim(std::atomic<bool>& sent, const std::wstring& state, bool identityValid) {
 if (!identityValid || !Key(state)) return false;
 bool expected=false; return sent.compare_exchange_strong(expected,true);
}
}