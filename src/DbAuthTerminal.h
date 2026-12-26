#pragma once
#include "DbServerError.h"
#include <vector>
#include <cstdint>
#include <cstddef>
namespace DbAuthTerminal {
enum class Result { Ok, Error, Invalid };
inline bool LenEnc(const std::vector<std::uint8_t>& p,std::size_t& pos){
 if(pos>=p.size())return false;auto b=p[pos++];if(b<0xfb)return true;
 std::size_t n=b==0xfc?2:b==0xfd?3:b==0xfe?8:0;if(!n||n>p.size()-pos)return false;pos+=n;return true;
}
inline Result Evaluate(const std::vector<std::uint8_t>& p,int& code,bool protocol41){
 code=0;if(!protocol41||p.empty())return Result::Invalid;
 if(p[0]==0x00){std::size_t pos=1;if(!LenEnc(p,pos)||!LenEnc(p,pos)||p.size()-pos<4)return Result::Invalid;return Result::Ok;}
 if(p[0]==0xff){if(p.size()<9||p[3]!='#')return Result::Invalid;for(std::size_t i=4;i<9;i++)if(!((p[i]>='0'&&p[i]<='9')||(p[i]>='A'&&p[i]<='Z')))return Result::Invalid;code=DbServerError::Parse(p);return code?Result::Error:Result::Invalid;}
 return Result::Invalid;
}
}
