#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>
namespace DbGreeting {
struct Result {std::uint32_t capabilities=0;std::vector<std::uint8_t> scramble;std::string plugin;};
inline bool Parse(const std::vector<std::uint8_t>& p,Result& out){
 out=Result{};std::size_t pos=0;auto take=[&](std::size_t n){if(n>p.size()-pos)return false;pos+=n;return true;};
 if(!take(1)||p[0]!=10)return false;
 auto begin=pos;while(pos<p.size()&&p[pos]!=0)++pos;if(pos==begin||pos>=p.size())return false;++pos;
 if(!take(4)||!take(8))return false;out.scramble.assign(p.begin()+pos-8,p.begin()+pos);
 if(!take(1)||p[pos-1]!=0||!take(2))return false;std::uint16_t low=p[pos-2]|(static_cast<std::uint16_t>(p[pos-1])<<8);
 if(!(low&0x0200))return false; // client implements protocol 4.1 only
 if(!take(1+2+2))return false;std::uint16_t high=p[pos-2]|(static_cast<std::uint16_t>(p[pos-1])<<8);out.capabilities=low|(static_cast<std::uint32_t>(high)<<16);
 if(!take(1))return false;std::uint8_t authLen=p[pos-1];if(!take(10))return false;
 constexpr std::uint32_t SECURE=0x8000,PLUGIN=0x80000;
 if(!(out.capabilities&SECURE))return false;
 // This client supports 20-byte MySQL native/caching scrambles only.
 if((out.capabilities&PLUGIN)&&authLen!=21)return false;
 if(!take(13)||p[pos-1]!=0)return false;out.scramble.insert(out.scramble.end(),p.begin()+pos-13,p.begin()+pos-1);
 if(out.capabilities&PLUGIN){begin=pos;while(pos<p.size()&&p[pos]!=0)++pos;if(pos==begin||pos>=p.size())return false;out.plugin.assign(reinterpret_cast<const char*>(p.data()+begin),pos-begin);++pos;}
 return out.scramble.size()==20;
}
}
