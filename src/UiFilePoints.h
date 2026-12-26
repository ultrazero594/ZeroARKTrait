#pragma once
#include <Windows.h>
#include <string>
#include <cstdint>
#include <limits>
#include <climits>

// UI file-points adapter: caller MUST hold the existing plugin g_fp_mu across Adjust.
// Other processes/manual edits to the points file are not coordinated by g_fp_mu.
namespace UiFilePoints {
enum class Result { Ok, NotCommitted, Unknown };
enum class Fault { None, BeforeWrite, AfterTemp, AfterReplace };
struct Guard {HANDLE h;explicit Guard(const std::wstring& p):h(CreateFileW((p+L".ui-lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr)){}~Guard(){if(h!=INVALID_HANDLE_VALUE)CloseHandle(h);}bool ok()const{return h!=INVALID_HANDLE_VALUE;}};
inline std::string Trim(std::string s){auto a=s.find_first_not_of(" \t\r");if(a==std::string::npos)return {};auto z=s.find_last_not_of(" \t\r");return s.substr(a,z-a+1);}
inline bool Value(const std::string& s,int& out){auto t=Trim(s);if(t.empty())return false;std::uint64_t v=0;for(char c:t){if(c<'0'||c>'9')return false;v=v*10+(c-'0');if(v>INT_MAX)return false;}out=static_cast<int>(v);return true;}
inline bool Read(const std::wstring& path,std::string& data,bool& exists){
 HANDLE f=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
 if(f==INVALID_HANDLE_VALUE){exists=false;return GetLastError()==ERROR_FILE_NOT_FOUND;}
 exists=true;LARGE_INTEGER n{};if(!GetFileSizeEx(f,&n)||n.QuadPart<0||n.QuadPart>16777216){CloseHandle(f);return false;}
 data.assign(static_cast<size_t>(n.QuadPart),'\0');DWORD got=0;const BOOL ok=data.empty()||ReadFile(f,&data[0],static_cast<DWORD>(data.size()),&got,nullptr);const BOOL closed=CloseHandle(f);return ok&&closed&&got==data.size();
}
inline bool Balance(const std::wstring& path,const std::string& eos,int& out){
 if(path.empty()||eos.empty()||eos.size()>128||eos.find_first_of("=|\r\n \t")!=std::string::npos)return false;
 Guard lock(path);if(!lock.ok())return false;const std::wstring backup=path+L".ui-bak";
 const DWORD attr=GetFileAttributesW(backup.c_str());if(attr!=INVALID_FILE_ATTRIBUTES||GetLastError()!=ERROR_FILE_NOT_FOUND)return false;
 std::string data;bool exists=false;if(!Read(path,data,exists)||!exists)return false;
 size_t pos=0;bool found=false;int value=0;
 while(pos<data.size()){
  size_t end=data.find('\n',pos);if(end==std::string::npos)end=data.size();std::string line=data.substr(pos,end-pos);size_t bom=0;
  if(pos==0&&line.size()>=3&&(unsigned char)line[0]==0xef&&(unsigned char)line[1]==0xbb&&(unsigned char)line[2]==0xbf)bom=3;
  auto content=Trim(line.substr(bom));if(!content.empty()&&content[0]!='#'&&content[0]!=';'){
   size_t eq=line.find('=',bom);if(eq!=std::string::npos&&Trim(line.substr(bom,eq-bom))==eos){if(found||!Value(line.substr(eq+1),value))return false;found=true;}
  }
  pos=end<data.size()?end+1:end;
 }
 if(!found)return false;out=value;return true;
}
inline Result Adjust(const std::wstring& path,const std::string& eos,int delta,int* now=nullptr,Fault fault=Fault::None){
 if(path.empty()||eos.empty()||eos.size()>128||eos.find_first_of("=|\r\n \t")!=std::string::npos||delta==0)return Result::NotCommitted;
 Guard lock(path);if(!lock.ok())return Result::NotCommitted;
 const std::wstring backup=path+L".ui-bak";
 const DWORD backupAttr=GetFileAttributesW(backup.c_str());
 if(backupAttr!=INVALID_FILE_ATTRIBUTES||GetLastError()!=ERROR_FILE_NOT_FOUND)return Result::Unknown;
 std::string data;bool exists=false;if(!Read(path,data,exists))return delta>0?Result::Unknown:Result::NotCommitted;
 if(!exists)return delta>0?Result::Unknown:Result::NotCommitted;
 size_t pos=0,valueStart=0,valueEnd=0;int value=0;bool found=false;
 while(pos<data.size()){
  size_t end=data.find('\n',pos);if(end==std::string::npos)end=data.size();
  std::string line=data.substr(pos,end-pos);size_t bom=0;if(pos==0&&line.size()>=3&&(unsigned char)line[0]==0xef&&(unsigned char)line[1]==0xbb&&(unsigned char)line[2]==0xbf)bom=3;
  auto content=Trim(line.substr(bom));if(!content.empty()&&content[0]!='#'&&content[0]!=';'){
   size_t eq=line.find('=',bom);if(eq!=std::string::npos&&Trim(line.substr(bom,eq-bom))==eos){
    if(found||!Value(line.substr(eq+1),value))return Result::NotCommitted;
    found=true;valueStart=pos+eq+1;valueEnd=end;if(valueEnd>valueStart&&data[valueEnd-1]=='\r')--valueEnd;
   }
  }
  pos=end<data.size()?end+1:end;
 }
 if(!found)return delta>0?Result::Unknown:Result::NotCommitted;
 const long long next=static_cast<long long>(value)+delta;if(next<0||next>INT_MAX)return Result::NotCommitted;
 data.replace(valueStart,valueEnd-valueStart,std::to_string(next));
 if(fault==Fault::BeforeWrite)return Result::NotCommitted;
 const std::wstring tmp=path+L".ui-tmp-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64());
 HANDLE f=CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_WRITE_THROUGH,nullptr);
 if(f==INVALID_HANDLE_VALUE)return Result::NotCommitted;
 DWORD written=0;const BOOL ok=WriteFile(f,data.data(),static_cast<DWORD>(data.size()),&written,nullptr);
 const BOOL flushed=ok&&written==data.size()?FlushFileBuffers(f):FALSE;const BOOL closed=CloseHandle(f);
 if(!ok||written!=data.size()||!flushed||!closed){DeleteFileW(tmp.c_str());return Result::NotCommitted;}
 if(fault==Fault::AfterTemp){DeleteFileW(tmp.c_str());return Result::NotCommitted;}
 const BOOL replaced=ReplaceFileW(path.c_str(),tmp.c_str(),backup.c_str(),0,nullptr,nullptr);
 if(!replaced){DeleteFileW(tmp.c_str());return Result::Unknown;}
 if(fault==Fault::AfterReplace)return Result::Unknown;
 std::string verify;bool present=false;if(!Read(path,verify,present)||!present||verify!=data)return Result::Unknown;
 if(!DeleteFileW(backup.c_str()))return Result::Unknown;
 if(now)*now=static_cast<int>(next);return Result::Ok;
}
}

