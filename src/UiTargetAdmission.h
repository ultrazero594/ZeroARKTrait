#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
namespace UiTargetAdmission {
class Table {
 std::mutex mu_;std::map<std::pair<std::uint32_t,std::uint32_t>,std::string> owners_;
public:
 bool Reserve(std::uint32_t a,std::uint32_t b,const std::string& owner){if(!a||owner.empty())return false;std::lock_guard<std::mutex> l(mu_);return owners_.emplace(std::make_pair(a,b),owner).second;}
 bool Release(std::uint32_t a,std::uint32_t b,const std::string& owner){std::lock_guard<std::mutex> l(mu_);auto it=owners_.find(std::make_pair(a,b));if(it==owners_.end()||it->second!=owner)return false;owners_.erase(it);return true;}
};
}