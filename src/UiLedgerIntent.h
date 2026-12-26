#pragma once
#include <Windows.h>
#include <string>
#include <vector>
#include <cstring>
#include <climits>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
namespace UiLedgerIntent {
inline bool Safe(const std::string& s) { if(s.empty()||s.size()>80)return false; for(char c:s) if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'))return false; return true; }
inline std::wstring W(const std::string& s) {return std::wstring(s.begin(),s.end());}
inline std::wstring Stem(const std::wstring& dir,const std::string& order,bool refund){return dir+L"\\"+W(order)+(refund?L"-refund":L"-charge");}
inline bool PutNew(const std::wstring& path,const char* bytes) {
 HANDLE h=CreateFileW(path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_WRITE_THROUGH,nullptr);
 if(h==INVALID_HANDLE_VALUE)return false;DWORD n=0;DWORD len=static_cast<DWORD>(strlen(bytes));
 bool ok=WriteFile(h,bytes,len,&n,nullptr)&&n==len&&FlushFileBuffers(h);bool closed=CloseHandle(h)!=FALSE;return ok&&closed;
}
inline std::string Fingerprint(const std::string& input) {
 BCRYPT_ALG_HANDLE alg=nullptr; BCRYPT_HASH_HANDLE hash=nullptr; DWORD objLen=0,got=0; unsigned char out[32]{};
 if(BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0)return "";
 bool ok=BCryptGetProperty(alg,BCRYPT_OBJECT_LENGTH,reinterpret_cast<PUCHAR>(&objLen),sizeof(objLen),&got,0)>=0;
 std::vector<unsigned char> obj(objLen); if(ok)ok=BCryptCreateHash(alg,&hash,obj.data(),objLen,nullptr,0,0)>=0;
 if(ok)ok=BCryptHashData(hash,reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())),static_cast<ULONG>(input.size()),0)>=0;
 if(ok)ok=BCryptFinishHash(hash,out,sizeof(out),0)>=0; if(hash)BCryptDestroyHash(hash); BCryptCloseAlgorithmProvider(alg,0); if(!ok)return "";
 static const char hex[]="0123456789abcdef";std::string r;for(auto b:out){r.push_back(hex[b>>4]);r.push_back(hex[b&15]);}return r;
}
inline bool Prepare(const std::wstring& dir,const std::string& order,bool refund,const std::string& target) {
 if(!Safe(order)||dir.empty()||target.size()!=64)return false;
 if(!CreateDirectoryW(dir.c_str(),nullptr)&&GetLastError()!=ERROR_ALREADY_EXISTS)return false;
 DWORD a=GetFileAttributesW(dir.c_str());if(a==INVALID_FILE_ATTRIBUTES||!(a&FILE_ATTRIBUTE_DIRECTORY)||(a&FILE_ATTRIBUTE_REPARSE_POINT))return false;
 const std::string body="PENDING|target-sha256="+target+"\n"; return PutNew(Stem(dir,order,refund)+L".pending",body.c_str());
}
inline bool ExactConfirmed(const std::wstring& path) {
 HANDLE h=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr); if(h==INVALID_HANDLE_VALUE)return false;
 BY_HANDLE_FILE_INFORMATION info{}; char buf[11]{};DWORD n=0;bool ok=GetFileInformationByHandle(h,&info)&&!(info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))&&ReadFile(h,buf,sizeof(buf),&n,nullptr)&&n==10&&memcmp(buf,"CONFIRMED\n",10)==0;CloseHandle(h);return ok;
}
inline bool Confirm(const std::wstring& dir,const std::string& order,bool refund){
 if(!Safe(order))return false;DWORD a=GetFileAttributesW(dir.c_str());if(a==INVALID_FILE_ATTRIBUTES||!(a&FILE_ATTRIBUTE_DIRECTORY)||(a&FILE_ATTRIBUTE_REPARSE_POINT))return false;
 std::wstring final=Stem(dir,order,refund)+L".confirmed";std::wstring temp=final+L".tmp-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetCurrentThreadId());
 if(!PutNew(temp,"CONFIRMED\n"))return false;if(!ExactConfirmed(temp)){DeleteFileW(temp.c_str());return false;}
 if(!MoveFileExW(temp.c_str(),final.c_str(),MOVEFILE_WRITE_THROUGH)){DeleteFileW(temp.c_str());return false;}return ExactConfirmed(final);
}
inline unsigned CountPending(const std::wstring& dir) {
 DWORD a=GetFileAttributesW(dir.c_str()); if(a==INVALID_FILE_ATTRIBUTES){DWORD e=GetLastError();return (e==ERROR_FILE_NOT_FOUND||e==ERROR_PATH_NOT_FOUND)?0:UINT_MAX;} if(!(a&FILE_ATTRIBUTE_DIRECTORY)||(a&FILE_ATTRIBUTE_REPARSE_POINT))return UINT_MAX;
 unsigned count=0; WIN32_FIND_DATAW f{};HANDLE h=FindFirstFileW((dir+L"\\*.pending").c_str(),&f);if(h==INVALID_HANDLE_VALUE)return (GetLastError()==ERROR_FILE_NOT_FOUND||GetLastError()==ERROR_PATH_NOT_FOUND)?0:UINT_MAX;
 do {std::wstring n=f.cFileName;if(n.size()<=8)continue;auto stem=n.substr(0,n.size()-8);if(!ExactConfirmed(dir+L"\\"+stem+L".confirmed"))++count;}while(FindNextFileW(h,&f));DWORD e=GetLastError();FindClose(h);return e==ERROR_NO_MORE_FILES?count:UINT_MAX;
}
}

