#pragma once
namespace UiDbAffected {
enum class Kind { Zero, One, Multiple };
inline Kind Classify(unsigned long long n){return n==0?Kind::Zero:(n==1?Kind::One:Kind::Multiple);}
}
