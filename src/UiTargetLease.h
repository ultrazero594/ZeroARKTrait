#pragma once
#include <Windows.h>
#include <cstdint>
#include <string>

// Isolated primitive candidate, not wired into any transaction path.
// Caller must prove a durable terminal outcome before Release; errors retain lease.
namespace UiTargetLease {
enum class Result { Acquired, Busy, Released, NotOwner, Error };
inline bool ValidOwner(const std::string& s) {
 if(s.empty()||s.size()>80)return false;
 for(unsigned char c:s)if(!((c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z')||c=='-'||c=='_'))return false;
 return true;
}
class Store {
 std::wstring dir_;
 struct Guard { HANDLE h; explicit Guard(const std::wstring& p):h(CreateFileW(p.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr)){} ~Guard(){if(h!=INVALID_HANDLE_VALUE)CloseHandle(h);} };
 bool Ready() const {
  const DWORD a=GetFileAttributesW(dir_.c_str());if(a==INVALID_FILE_ATTRIBUTES||!(a&FILE_ATTRIBUTE_DIRECTORY))return false;
  HANDLE f=CreateFileW((dir_+L".initialized").c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
  if(f==INVALID_HANDLE_VALUE)return false;char b[16]{};DWORD n=0;const BOOL ok=ReadFile(f,b,sizeof(b),&n,nullptr);const BOOL closed=CloseHandle(f);
  return ok&&closed&&std::string(b,n)=="READY\n";
 }
 std::wstring Base(std::uint32_t a,std::uint32_t b)const{return dir_+L"\\T_"+std::to_wstring(a)+L"_"+std::to_wstring(b);}
public:
 explicit Store(std::wstring dir):dir_(std::move(dir)){}
 Result Reserve(std::uint32_t a,std::uint32_t b,const std::string& owner) {
  if(!a||!ValidOwner(owner)||!Ready())return Result::Error;auto base=Base(a,b);Guard g(base+L".lock");if(g.h==INVALID_HANDLE_VALUE)return Result::Busy;
  HANDLE f=CreateFileW((base+L".lease").c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_WRITE_THROUGH,nullptr);
  if(f==INVALID_HANDLE_VALUE){auto err=GetLastError();return err==ERROR_FILE_EXISTS||err==ERROR_ALREADY_EXISTS?Result::Busy:Result::Error;}
  const std::string data="V1|"+owner+"\n";DWORD n=0;BOOL ok=WriteFile(f,data.data(),static_cast<DWORD>(data.size()),&n,nullptr)&&n==data.size()&&FlushFileBuffers(f);BOOL closed=CloseHandle(f);
  return ok&&closed?Result::Acquired:Result::Error; // incomplete file intentionally remains held
 }
 Result Release(std::uint32_t a,std::uint32_t b,const std::string& owner) {
  if(!a||!ValidOwner(owner)||!Ready())return Result::Error;auto base=Base(a,b);Guard g(base+L".lock");if(g.h==INVALID_HANDLE_VALUE)return Result::Busy;
  HANDLE f=CreateFileW((base+L".lease").c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);if(f==INVALID_HANDLE_VALUE)return Result::Error;
  char buf[128]{};DWORD n=0;BOOL ok=ReadFile(f,buf,sizeof(buf),&n,nullptr);BOOL closed=CloseHandle(f);if(!ok||!closed)return Result::Error;
  if(std::string(buf,n)!="V1|"+owner+"\n")return Result::NotOwner;
  return DeleteFileW((base+L".lease").c_str())?Result::Released:Result::Error;
 }
};
}