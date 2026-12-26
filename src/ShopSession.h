#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <utility>

// Game-thread requests. The owner also holds g_push_mu when sharing state with unload.
// No raw UObject address is a durable session key. Possessing a mount does not change
// the survivor; respawning, reconnecting or recycling an object slot does.
namespace ShopSession {
using Handle = std::pair<int,int>;
struct Owner {
    Handle controller;
    Handle survivor;
    std::uint64_t player = 0;
    bool operator==(const Owner&) const = default;
};
using Owners = std::map<std::wstring,Owner>;
using Payloads = std::map<std::wstring,std::wstring>;

inline bool Ready(const Owners& owners,const Payloads& payloads,
                  const std::wstring& eos,const Owner& current) {
    auto it=owners.find(eos);
    if (!current.player || eos.empty() || it==owners.end() || it->second!=current) return false;
    auto p=payloads.find(eos);
    return p!=payloads.end() && p->second.compare(0,7,L"POINTS|")==0 &&
        p->second.find(L'|',7)!=std::wstring::npos;
}

// At most one pending STATUS per authenticated account. No purchase code or offer
// token is stored here. Resolve open orders only after this owner's catalog is ready.
class ColdStatus {
    struct Request { Owner owner; std::wstring sid; std::uint64_t accepted; };
    std::map<std::wstring,Request> waiting;
public:
    void Queue(const std::wstring& eos,Owner key,const std::wstring& sid,std::uint64_t now) {
        if (eos.empty() || !key.player || sid.empty()) return;
        // Keep one retry of a SID from extending a dead session indefinitely.
        auto old=waiting.find(eos);
        if (old!=waiting.end() && old->second.owner==key && old->second.sid==sid &&
            now-old->second.accepted<8000) return;
        waiting.insert_or_assign(eos,Request{key,sid,now});
    }
    bool Any(std::uint64_t now) {
        for(auto it=waiting.begin();it!=waiting.end();) {
            if(now-it->second.accepted>=8000) it=waiting.erase(it);else ++it;
        }
        return !waiting.empty();
    }
    bool Wants(const std::wstring& eos,const Owner& owner) const {
        auto it=waiting.find(eos);
        return it!=waiting.end() && it->second.owner==owner;
    }
    std::wstring Take(const std::wstring& eos,const Owner& owner,std::uint64_t now) {
        auto it=waiting.find(eos);
        if(it==waiting.end() || it->second.owner!=owner) return {};
        std::wstring sid;
        if(now-it->second.accepted<8000) sid.swap(it->second.sid);
        waiting.erase(it);
        return sid;
    }
    void Cancel(const std::wstring& eos){ waiting.erase(eos); }
    void KeepOnline(const std::map<std::wstring,int>& seen) {
        for(auto it=waiting.begin();it!=waiting.end();) {
            if(!seen.count(it->first)) it=waiting.erase(it);else ++it;
        }
    }
    void Clear(){ waiting.clear(); }
};
}