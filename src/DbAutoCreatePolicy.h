#pragma once
#include <string>
namespace DbAutoCreatePolicy {
inline bool MayInsert(bool allowedByCall,bool enabled){return allowedByCall && enabled;}
inline bool MayCreateLedger(bool enabled){return enabled;}
template<class OpenTarget,class CreateDatabase,class CreateTable> bool Bootstrap(std::string& err,OpenTarget open,CreateDatabase createDb,CreateTable createTable) {
 int serverError=0;
 if(open(serverError,err)) return createTable(err);
 if(serverError!=1049)return false;
 if(!createDb(err))return false;
 serverError=0;
 if(!open(serverError,err))return false;
 return createTable(err);
}
template<class F> bool Run(bool enabled,std::string& err,F create) {
 if(!enabled){err="auto_create disabled";return false;}
 return create();
}
}
