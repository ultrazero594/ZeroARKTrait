#pragma once
#include <string>
namespace UiTransaction {
enum class Outcome { Ok, NotCommitted, Unknown };
enum class Result { Delivered, Refunded, Rejected, Review };
// Adapter supplies durable journal, real backend/engine calls and pending notification.
struct Adapter {
 virtual ~Adapter()=default;
 virtual bool Write(const char* state)=0;
 virtual Outcome Charge()=0;
 virtual Outcome Deliver()=0;
 virtual Outcome Refund()=0;
 virtual void Pending()=0;
};
inline Result Run(Adapter& a) {
 try {
  if(!a.Write("CHARGING"))return Result::Review;
  a.Pending();
  const auto charge=a.Charge();
  if(charge==Outcome::NotCommitted)return a.Write("REJECTED")?Result::Rejected:Result::Review;
  if(charge!=Outcome::Ok)return Result::Review;
  if(!a.Write("DELIVERING"))return Result::Review;
  const auto delivery=a.Deliver();
  if(delivery==Outcome::Ok)return a.Write("DELIVERED")?Result::Delivered:Result::Review;
  if(delivery==Outcome::Unknown)return Result::Review;
  if(!a.Write("REFUNDING"))return Result::Review;
  if(a.Refund()!=Outcome::Ok)return Result::Review;
  return a.Write("REFUNDED")?Result::Refunded:Result::Review;
 } catch(...) { return Result::Review; }
}
}
