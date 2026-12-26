#pragma once
#include <algorithm>
#include <cstddef>
#include <map>
#include <utility>
#include <vector>
namespace QuoteFairQueue {
template<class Key> bool Allow(std::map<Key,unsigned long long>& last, const Key& key, unsigned long long now) {
 if(last.size()>256) for(auto it=last.begin();it!=last.end();) { if(now-it->second>60000)it=last.erase(it);else ++it; }
 auto previous=last.find(key);
 if(previous!=last.end() && now-previous->second<300) return false;
 if(last.size()>=512 && previous==last.end()) return false;
 last[key]=now; return true;
}
template<class Item, class Same>
bool Enqueue(std::vector<Item>& queue, Item item, unsigned long long now, Same same) {
 queue.erase(std::remove_if(queue.begin(), queue.end(), [now](const Item& q){ return now - q.accepted > 5000; }), queue.end());
 for (auto& queued : queue) if (same(queued,item)) { queued=std::move(item); return true; }
 if (queue.size()>=32) return false;
 queue.push_back(std::move(item)); return true;
}
template<class Item> std::vector<Item> Take(std::vector<Item>& queue) {
 const size_t count=(std::min)(size_t(4),queue.size());
 std::vector<Item> batch(queue.begin(),queue.begin()+count);
 queue.erase(queue.begin(),queue.begin()+count);return batch;
}
}
