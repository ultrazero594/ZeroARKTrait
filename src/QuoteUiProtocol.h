#pragma once
#include "UiRequestId.h"
#include <cstdint>
#include <limits>
#include <string>
#include <vector>
namespace QuoteUiProtocol {
struct Request { std::wstring requestId, trait; std::uint32_t id1=0,id2=0; int tier=0; };
inline bool Decimal(const std::wstring& s, std::uint32_t& out) {
 if(s.empty() || s.size()>10) return false; std::uint64_t v=0;
 for(wchar_t c:s){if(c<L'0'||c>L'9')return false;v=v*10+static_cast<unsigned>(c-L'0');if(v>(std::numeric_limits<std::uint32_t>::max)())return false;}
 out=static_cast<std::uint32_t>(v);return true;
}
inline bool RequestId(const std::wstring& s){return UiRequestId::Valid(s);}
inline bool BodyBudget(const std::wstring& s){if(s.empty()||s.size()>256)return false;for(wchar_t c:s)if(c<32||c==127)return false;return true;}
inline bool Parse(const std::vector<std::wstring>& t,Request& q){
 if(t.size()!=5 || !RequestId(t[0]) || t[1].empty() || t[1].size()>80)return false;
 for(wchar_t c:t[1])if(c==L'|'||c==L'='||c<=32||c==127)return false;
 std::uint32_t tier=0;if(!Decimal(t[2],tier)||tier<1||tier>3||!Decimal(t[3],q.id1)||q.id1==0||!Decimal(t[4],q.id2))return false;
 q.requestId=t[0];q.trait=t[1];q.tier=static_cast<int>(tier);return true;
}
inline std::wstring Reply(const std::wstring& id,const wchar_t* state,int price=-1){
 if(!RequestId(id))return L"";std::wstring r=L"QID="+id+L"|QSTATE="+state;if(price>=0)r+=L"|PRICE="+std::to_wstring(price);return r;
}
}
