#pragma once
#include <map>
#include <string>
#include <vector>
namespace UiLegacyGate {
enum class Result { Clear, Blocked, Invalid };
inline bool Safe(const std::string& s){if(s.empty()||s.size()>256)return false;for(unsigned char c:s)if(c<=32||c==127||c=='|')return false;return true;}
inline Result Parse(const std::string& bytes,const std::string& eos){
 if(!Safe(eos)||(!bytes.empty()&&bytes.back()!='\n'))return Result::Invalid;
 std::map<std::string,std::pair<std::string,std::string>> last;
 size_t start=0;while(start<bytes.size()){
  const size_t end=bytes.find('\n',start);if(end==std::string::npos)return Result::Invalid;
  std::string line=bytes.substr(start,end-start);if(!line.empty()&&line.back()=='\r')line.pop_back();
  std::vector<std::string> f;size_t p=0;while(true){auto q=line.find('|',p);if(q==std::string::npos){f.push_back(line.substr(p));break;}f.push_back(line.substr(p,q-p));p=q+1;}
  if(f.size()!=12||f[0]!="ORDER"||!Safe(f[2])||!Safe(f[3]))return Result::Invalid;
  const auto& state=f[1];if(state!="PENDING"&&state!="DELIVERING"&&state!="REFUNDING"&&state!="CHARGE_UNCLEAR"&&state!="DELIVERED"&&state!="REFUNDED")return Result::Invalid;
  auto it=last.find(f[2]);if(it!=last.end()&&it->second.first!=f[3])return Result::Invalid;
  last[f[2]]=std::make_pair(f[3],state);start=end+1;
 }
 for(const auto& item:last){const auto& v=item.second;if(v.first==eos&&v.second!="DELIVERED"&&v.second!="REFUNDED")return Result::Blocked;}
 return Result::Clear;
}
}
