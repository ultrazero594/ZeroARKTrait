#pragma once
#include <string>
namespace UiPurchaseProtocol {
inline std::wstring Reply(const std::wstring& qid,const wchar_t* state,const std::wstring& order,bool includeOrder) {
 std::wstring out=L"QID="+qid+L"|BSTATE="+state;
 if(includeOrder)out+=L"|ORDER="+order;
 return out;
}
}