#pragma once
#include "UiDurableAppend.h"
#include "UiRequestId.h"
#include <Windows.h>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <cstdint>
#include <limits>

// UI-only append-only journal. The caller must never perform an external side effect
// unless the corresponding pre-intent append returned true. Failures are ambiguous.
namespace TargetGuardJournal {
struct Record {
 std::string order,eos,trait,state; unsigned int id1=0,id2=0,tier=0,amount=0; std::string qid;
};
struct TargetRecord { std::string owner,kind,state; unsigned int id1=0,id2=0; };
struct Scan { bool ok=false; std::map<std::string,Record> orders; std::map<std::string,Record> latestByEos; std::map<std::string,TargetRecord> targets; };
inline bool Safe(const std::string& s, size_t max) {
 if(s.empty()||s.size()>max)return false;
 for(unsigned char c:s)if(c<=32||c==127||c=='|'||c=='=')return false;
 return true;
}
inline bool Dec(const std::string& s, unsigned int& out) {
 if(s.empty()||s.size()>10)return false; std::uint64_t n=0;
 for(char c:s){if(c<'0'||c>'9')return false;n=n*10+(c-'0');if(n>UINT32_MAX)return false;}
 if(s.size()>1&&s[0]=='0')return false;out=static_cast<unsigned int>(n);return true;
}
inline bool ValidQid(const std::string& s){return UiRequestId::Valid(s);}
inline bool Known(const std::string& s) {
 return s=="CHARGING"||s=="DELIVERING"||s=="REFUNDING"||s=="REVIEW"||s=="DELIVERED"||s=="REFUNDED"||s=="REJECTED";
}
inline bool Terminal(const std::string& s) {return s=="DELIVERED"||s=="REFUNDED"||s=="REJECTED";}
inline bool Transition(const std::string& from,const std::string& to){
 if(from.empty())return to=="CHARGING";
 if(from=="CHARGING")return to=="DELIVERING"||to=="REFUNDING"||to=="REVIEW"||to=="REJECTED";
 if(from=="DELIVERING")return to=="DELIVERED"||to=="REFUNDING"||to=="REVIEW";
 if(from=="REFUNDING")return to=="REFUNDED"||to=="REVIEW";
 return false;
}
inline bool Same(const Record& a,const Record& b) {
 return a.order==b.order&&a.eos==b.eos&&a.trait==b.trait&&a.id1==b.id1&&a.id2==b.id2&&a.tier==b.tier&&a.amount==b.amount&&a.qid==b.qid;
}
inline bool Valid(const Record& r){return Safe(r.order,80)&&Safe(r.eos,128)&&Safe(r.trait,256)&&Known(r.state)&&r.id1!=0&&r.tier>=1&&r.tier<=3&&ValidQid(r.qid);}
inline std::string Checksum(const std::string& input) {
 std::uint32_t crc=0xffffffffU;for(unsigned char c:input){crc^=c;for(int i=0;i<8;++i)crc=(crc>>1)^(0xedb88320U & (0U-(crc&1U)));}crc^=0xffffffffU;
 static const char hex[]="0123456789abcdef";std::string out(8,'0');for(int i=7;i>=0;--i){out[i]=hex[crc&15U];crc>>=4;}return out;
}
inline std::string Encode(const Record& r){const std::string body="UI1|"+r.order+"|"+r.eos+"|"+r.trait+"|"+std::to_string(r.id1)+"|"+std::to_string(r.id2)+"|"+std::to_string(r.tier)+"|"+std::to_string(r.amount)+"|"+r.state+"|"+r.qid;return body+"|"+Checksum(body)+"\n";}
inline bool Parse(const std::string& line,Record& r){
 std::vector<std::string> f;size_t p=0;
 while(true){size_t q=line.find('|',p);if(q==std::string::npos){f.push_back(line.substr(p));break;}f.push_back(line.substr(p,q-p));p=q+1;}
 if(f.size()!=11||f[0]!="UI1")return false;const auto cut=line.rfind('|');if(cut==std::string::npos||f[10]!=Checksum(line.substr(0,cut)))return false;
 r.order=f[1];r.eos=f[2];r.trait=f[3];r.state=f[8];r.qid=f[9];
 return Dec(f[4],r.id1)&&Dec(f[5],r.id2)&&Dec(f[6],r.tier)&&Dec(f[7],r.amount)&&Valid(r);
}
// Versioned non-UI intent, separate from UI orders and status responses.
inline bool TargetWord(const std::string& s) { if(s.empty()||s.size()>80)return false;for(unsigned char c:s)if(!((c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z')||c=='_'||c=='-'))return false;return true; }
inline bool TargetValid(const TargetRecord& r) {return TargetWord(r.owner)&&(r.kind=="UI"||r.kind=="LEGACY"||r.kind=="ADMIN"||r.kind=="REDEEM")&&r.id1!=0&&(r.state=="HELD"||r.state=="REVIEW"||r.state=="RELEASED");}
inline bool TargetTransition(const std::string& a,const std::string& b) {return (a.empty()&&b=="HELD")||(a=="HELD"&&(b=="REVIEW"||b=="RELEASED"))||(a=="REVIEW"&&b=="RELEASED");}
inline bool TargetSame(const TargetRecord& a,const TargetRecord& b) {return a.owner==b.owner&&a.kind==b.kind&&a.id1==b.id1&&a.id2==b.id2;}
inline std::string TargetEncode(const TargetRecord& r){const auto b="TG1|"+r.owner+"|"+r.kind+"|"+std::to_string(r.id1)+"|"+std::to_string(r.id2)+"|"+r.state;return b+"|"+Checksum(b)+"\n";}
inline bool TargetParse(const std::string& line,TargetRecord& r){std::vector<std::string> f;size_t p=0;while(true){auto q=line.find('|',p);if(q==std::string::npos){f.push_back(line.substr(p));break;}f.push_back(line.substr(p,q-p));p=q+1;}if(f.size()!=7||f[0]!="TG1")return false;auto cut=line.rfind('|');if(cut==std::string::npos||f[6]!=Checksum(line.substr(0,cut)))return false;r.owner=f[1];r.kind=f[2];r.state=f[5];return Dec(f[3],r.id1)&&Dec(f[4],r.id2)&&TargetValid(r);}
inline bool TargetOccupied(const Scan& s,unsigned int id1,unsigned int id2){for(const auto& i:s.orders)if(i.second.id1==id1&&i.second.id2==id2&&!Terminal(i.second.state))return true;for(const auto& i:s.targets)if(i.second.id1==id1&&i.second.id2==id2&&i.second.state!="RELEASED")return true;return false;}
enum class TargetResult { Ok, Busy, Invalid, Unavailable };
inline bool OpenFor(const Scan& scan,const std::string& eos,std::vector<std::string>& out) {
 out.clear();if(!scan.ok||!Safe(eos,128))return false;
 for(const auto& item:scan.orders)if(item.second.eos==eos&&!Terminal(item.second.state))out.push_back(item.first);
 return true;
}
class Journal {
 std::wstring path_; std::mutex mu_;
 struct FileGuard {
  HANDLE h;
  explicit FileGuard(const std::wstring& path):h(CreateFileW((path+L".lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr)){}
  ~FileGuard(){if(h!=INVALID_HANDLE_VALUE)CloseHandle(h);}
  bool ok()const{return h!=INVALID_HANDLE_VALUE;}
 };
 bool Marker(std::string& state) {
  const std::wstring marker=path_+L".initialized";
  HANDLE m=CreateFileW(marker.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
  if(m==INVALID_HANDLE_VALUE)return false; // provisioning requires explicit migration gate
  char buf[16]{};DWORD n=0;const BOOL ok=ReadFile(m,buf,sizeof(buf),&n,nullptr);const BOOL closed=CloseHandle(m);
  if(!ok||!closed)return false;const std::string bytes(buf,n);
  if(bytes=="EMPTY\n")state="EMPTY";else if(bytes=="USED\n")state="USED";else return false;
  return true;
 }
 bool MarkUsed(){
  const std::wstring marker=path_+L".initialized",tmp=marker+L".tmp";
  HANDLE f=CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_WRITE_THROUGH,nullptr);
  if(f==INVALID_HANDLE_VALUE)return false;const char bytes[]="USED\n";DWORD n=0;
  const BOOL ok=WriteFile(f,bytes,5,&n,nullptr)&&n==5&&FlushFileBuffers(f);const BOOL closed=CloseHandle(f);
  if(!ok||!closed){DeleteFileW(tmp.c_str());return false;}
  return ReplaceFileW(marker.c_str(),tmp.c_str(),nullptr,0,nullptr,nullptr)!=FALSE;
 }
 Scan ReadLocked(){
  Scan out;std::string marker;if(!Marker(marker))return out;
  HANDLE f=CreateFileW(path_.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
  if(f==INVALID_HANDLE_VALUE)return out;
  LARGE_INTEGER n{};if(!GetFileSizeEx(f,&n)||n.QuadPart<0||n.QuadPart>16777216||
     (marker=="EMPTY"&&n.QuadPart!=0)||(marker=="USED"&&n.QuadPart==0)){CloseHandle(f);return out;}
  std::string data(static_cast<size_t>(n.QuadPart),'\0'); DWORD got=0;
  const BOOL ok=data.empty()||ReadFile(f,&data[0],static_cast<DWORD>(data.size()),&got,nullptr);
  const BOOL closed=CloseHandle(f);
  if(!ok||!closed||got!=data.size()||(!data.empty()&&data.back()!='\n'))return out;
  size_t start=0;while(start<data.size()){
   size_t end=data.find('\n',start);if(end==std::string::npos)return Scan{};
   const std::string line=data.substr(start,end-start);
   if(line.compare(0,4,"TG1|")==0){TargetRecord t;if(!TargetParse(line,t))return Scan{};auto it=out.targets.find(t.owner);if(it==out.targets.end()){if(!TargetTransition("",t.state)||TargetOccupied(out,t.id1,t.id2))return Scan{};out.targets.emplace(t.owner,t);}else{if(!TargetSame(it->second,t)||!TargetTransition(it->second.state,t.state))return Scan{};it->second=t;}start=end+1;continue;}
   Record r;if(!Parse(line,r))return Scan{};
   auto it=out.orders.find(r.order);
   if(it==out.orders.end()){if(!Transition("",r.state))return Scan{};out.orders.emplace(r.order,r);}
   else {if(!Same(it->second,r)||!Transition(it->second.state,r.state))return Scan{};it->second=r;}
   out.latestByEos[r.eos]=r;
   start=end+1;
  }
  std::map<std::pair<unsigned int,unsigned int>,std::string> occupied;
  for(const auto& i:out.targets) if(i.second.state!="RELEASED") {
   const auto key=std::make_pair(i.second.id1,i.second.id2);if(!occupied.emplace(key,i.first).second)return Scan{};
  }
  out.ok=true;return out;
 }
public:
 explicit Journal(std::wstring path):path_(std::move(path)){}
 Scan Read(){std::lock_guard<std::mutex> l(mu_);FileGuard gate(path_+L".gate");if(!gate.ok())return Scan{};FileGuard g(path_);if(!g.ok())return Scan{};return ReadLocked();}
 // HELD is reserved before side effects. REVIEW remains occupied. The caller may
 // request RELEASED only after durable terminal evidence or explicit reconciliation.
 TargetResult BeginTarget(const TargetRecord& r){
  if(!TargetValid(r)||r.state!="HELD")return TargetResult::Invalid;
  std::lock_guard<std::mutex> l(mu_);FileGuard gate(path_+L".gate");if(!gate.ok())return TargetResult::Unavailable;FileGuard g(path_);if(!g.ok())return TargetResult::Unavailable;Scan s=ReadLocked();if(!s.ok)return TargetResult::Unavailable;
  if(s.targets.count(r.owner))return TargetResult::Invalid;
  if(TargetOccupied(s,r.id1,r.id2))return TargetResult::Busy;
  if(s.orders.empty()&&s.targets.empty()&&!MarkUsed())return TargetResult::Unavailable;
  return UiDurableAppend(path_,TargetEncode(r))?TargetResult::Ok:TargetResult::Unavailable;
 }
 TargetResult AdvanceTarget(const TargetRecord& r,bool terminalEvidence){
  if(!TargetValid(r)||r.state=="HELD"||(r.state=="RELEASED"&&!terminalEvidence))return TargetResult::Invalid;
  std::lock_guard<std::mutex> l(mu_);FileGuard gate(path_+L".gate");if(!gate.ok())return TargetResult::Unavailable;FileGuard g(path_);if(!g.ok())return TargetResult::Unavailable;Scan s=ReadLocked();if(!s.ok)return TargetResult::Unavailable;
  auto it=s.targets.find(r.owner);if(it==s.targets.end()||!TargetSame(it->second,r)||!TargetTransition(it->second.state,r.state))return TargetResult::Invalid;
  return UiDurableAppend(path_,TargetEncode(r))?TargetResult::Ok:TargetResult::Unavailable;
 }
 bool Append(const Record& r){
  if(!Valid(r))return false;std::lock_guard<std::mutex> l(mu_);FileGuard gate(path_+L".gate");if(!gate.ok())return false;FileGuard g(path_);if(!g.ok())return false;Scan s=ReadLocked();if(!s.ok)return false;
  auto it=s.orders.find(r.order);if(it==s.orders.end()){
   if(!Transition("",r.state))return false;
   if(TargetOccupied(s,r.id1,r.id2))return false;
   for(const auto& item:s.orders) if(item.second.eos==r.eos &&
      (item.second.qid==r.qid || !Terminal(item.second.state))) return false;
  } else if(!Same(it->second,r)||!Transition(it->second.state,r.state))return false;
  if(s.orders.empty()&&s.targets.empty()&&!MarkUsed())return false;
  return UiDurableAppend(path_,Encode(r));
 }
};
}
