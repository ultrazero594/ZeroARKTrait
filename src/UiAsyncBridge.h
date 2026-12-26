#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <chrono>
namespace UiAsync {
struct Task {std::mutex mu;std::condition_variable cv;std::function<void()> fn;bool started=false,done=false,cancelled=false;};
class Dispatcher {
 std::mutex mu_;std::deque<std::shared_ptr<Task>> q_;bool stopping_=false;const size_t limit_;
public:
 explicit Dispatcher(size_t limit=64):limit_(limit){}
 std::shared_ptr<Task> Post(std::function<void()> fn){auto t=std::make_shared<Task>();t->fn=std::move(fn);std::lock_guard<std::mutex> l(mu_);if(stopping_||q_.size()>=limit_)return {};q_.push_back(t);return t;}
 bool Wait(const std::shared_ptr<Task>& t,std::chrono::milliseconds timeout){
  if(!t)return false;std::unique_lock<std::mutex> l(t->mu);
  if(!t->cv.wait_for(l,timeout,[&]{return t->done||t->cancelled;})){
   if(!t->started){t->cancelled=true;return false;}
   t->cv.wait(l,[&]{return t->done||t->cancelled;});
  }
  return t->done&&!t->cancelled;
 }
 void Pump(size_t max=8){for(size_t i=0;i<max;++i){std::shared_ptr<Task> t;{std::lock_guard<std::mutex> l(mu_);if(q_.empty())return;t=q_.front();q_.pop_front();}{std::lock_guard<std::mutex> l(t->mu);if(t->cancelled){t->cv.notify_all();continue;}t->started=true;}try{t->fn();}catch(...){} {std::lock_guard<std::mutex> l(t->mu);t->done=true;}t->cv.notify_all();}}
 void Stop(){std::deque<std::shared_ptr<Task>> pending;{std::lock_guard<std::mutex> l(mu_);stopping_=true;pending.swap(q_);}for(auto& t:pending){std::lock_guard<std::mutex> l(t->mu);if(!t->started)t->cancelled=true;t->cv.notify_all();}}
};
class Worker {
 struct Work {std::function<void()> run,cancel;};
 struct State {std::mutex mu;std::condition_variable cv;std::deque<Work> q;bool stop=false;};
 std::shared_ptr<State> s_=std::make_shared<State>();const size_t limit_;
public:
 explicit Worker(size_t limit=32):limit_(limit){auto s=s_;std::thread([s]{for(;;){std::function<void()> f;{std::unique_lock<std::mutex> l(s->mu);s->cv.wait(l,[&]{return s->stop||!s->q.empty();});if(s->stop&&s->q.empty())return;f=std::move(s->q.front().run);s->q.pop_front();}try{f();}catch(...){}}}).detach();}
 bool Enqueue(std::function<void()> f,std::function<void()> cancel={}){std::lock_guard<std::mutex> l(s_->mu);if(s_->stop||s_->q.size()>=limit_)return false;s_->q.push_back(Work{std::move(f),std::move(cancel)});s_->cv.notify_one();return true;}
 void Stop(){std::deque<Work> pending;{std::lock_guard<std::mutex> l(s_->mu);s_->stop=true;pending.swap(s_->q);s_->cv.notify_all();}for(auto& w:pending)if(w.cancel){try{w.cancel();}catch(...){}}}
};
}
