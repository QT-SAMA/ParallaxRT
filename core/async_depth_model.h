#pragma once
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include "core/depth_estimator.h"
namespace parallaxrt {
// Loading never holds the video processing lock. The worker pins this module and
// owns canceled/retired sessions, so graph teardown and model replacement are safe.
class AsyncDepthModel {
 struct State {
  std::mutex mutex;std::condition_variable changed;
  std::atomic_bool done{false},cancelled{false};bool consumed=false;
  std::shared_ptr<DepthEstimator> result;std::string error;
 };
 struct Context {std::shared_ptr<State> state;std::filesystem::path path;ExecutionProvider provider;int size;HMODULE module;};
 std::shared_ptr<State> state_;
 static DWORD WINAPI worker(void* data){
  HMODULE module=nullptr;
  {
   std::unique_ptr<Context> context(static_cast<Context*>(data));module=context->module;auto state=context->state;
   try{
    std::shared_ptr<DepthEstimator> model;
    {static std::mutex builds;std::lock_guard<std::mutex> serial(builds);
     if(!state->cancelled.load())model=std::make_shared<DepthEstimator>(context->path,context->provider,context->size,&state->cancelled);
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    if(!state->cancelled.load()){
     state->result=std::move(model);state->done.store(true);
     state->changed.wait(lock,[&]{return state->consumed||state->cancelled.load();});
    }
    // The old active session was swapped into result by take(). Dispose here,
    // outside the video thread and outside the state lock.
    auto retired=std::move(state->result);lock.unlock();
    // Pending/completed depth jobs can still retain the old session. Keep our
    // reference until they drain so their release cannot run ORT destruction
    // on the video delivery thread.
    while(retired&&retired.use_count()>1)Sleep(10);
    retired.reset();
   }catch(const std::exception& error){std::lock_guard<std::mutex> lock(state->mutex);state->error=error.what();state->done.store(true);}
   catch(...){std::lock_guard<std::mutex> lock(state->mutex);state->error="Unknown background model load failure";state->done.store(true);}
  }
  FreeLibraryAndExitThread(module,0);
 }
public:
 AsyncDepthModel(const std::filesystem::path& path,ExecutionProvider provider,int size):state_(std::make_shared<State>()){
  HMODULE module=nullptr;
  if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,reinterpret_cast<LPCWSTR>(&worker),&module))throw std::runtime_error("Cannot retain model loader module");
  auto context=std::make_unique<Context>(Context{state_,path,provider,size,module});
  auto thread=CreateThread(nullptr,0,worker,context.get(),0,nullptr);
  if(!thread){FreeLibrary(module);throw std::runtime_error("Cannot start background model loader");}
  context.release();CloseHandle(thread);
 }
 ~AsyncDepthModel(){state_->cancelled=true;state_->changed.notify_all();}
 bool done()const noexcept{return state_->done.load();}
 bool take(std::shared_ptr<DepthEstimator>& active,std::string& error){
  if(!done())return false;
  {std::lock_guard<std::mutex> lock(state_->mutex);error=state_->error;if(state_->result)active.swap(state_->result);state_->consumed=true;}
  state_->changed.notify_all();return error.empty()&&bool(active);
 }
};
}
