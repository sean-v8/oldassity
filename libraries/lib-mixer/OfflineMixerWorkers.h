#pragma once

#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Process one bounded batch at a time. The calling thread services source
// reads and output observers so project I/O never moves to a DSP worker.
class OfflineMixerWorkers final
{
public:
   explicit OfflineMixerWorkers(size_t count) : mOwner{std::this_thread::get_id()}
   {
      try {
         for (size_t i = 0; i < count; ++i)
            mThreads.emplace_back([this] { Work(); });
      }
      catch (...) {
         Stop();
         throw;
      }
   }

   ~OfflineMixerWorkers() { Stop(); }
   size_t Size() const { return mThreads.size(); }

   template<typename Function>
   auto OnOwner(Function function) -> decltype(function())
   {
      if (std::this_thread::get_id() == mOwner)
         return function();
      auto task = std::make_shared<std::packaged_task<decltype(function())()>>(
         std::move(function));
      auto result = task->get_future();
      {
         std::lock_guard lock{mMutex};
         mOwnerTasks.emplace_back([task] { (*task)(); });
      }
      mOwnerReady.notify_one();
      return result.get();
   }

   void Run(size_t count, std::function<void(size_t)> function)
   {
      std::unique_lock lock{mMutex};
      mFunction = std::move(function);
      mNext = 0;
      mCount = mRemaining = count;
      mError = {};
      mWorkReady.notify_all();
      while (mRemaining) {
         mOwnerReady.wait(lock, [&] { return !mRemaining || !mOwnerTasks.empty(); });
         while (!mOwnerTasks.empty()) {
            auto task = std::move(mOwnerTasks.front());
            mOwnerTasks.pop_front();
            lock.unlock();
            task();
            lock.lock();
         }
      }
      mFunction = {};
      if (mError)
         std::rethrow_exception(mError);
   }

private:
   void Work()
   {
      std::unique_lock lock{mMutex};
      while (true) {
         mWorkReady.wait(lock, [&] { return mStop || mNext < mCount; });
         if (mStop)
            return;
         const auto index = mNext++;
         lock.unlock();
         std::exception_ptr error;
         try {
            mFunction(index);
         }
         catch (...) {
            error = std::current_exception();
         }
         lock.lock();
         if (error && !mError)
            mError = error;
         --mRemaining;
         mOwnerReady.notify_one();
      }
   }

   void Stop()
   {
      {
         std::lock_guard lock{mMutex};
         mStop = true;
      }
      mWorkReady.notify_all();
      for (auto &thread : mThreads)
         thread.join();
   }

   const std::thread::id mOwner;
   std::mutex mMutex;
   std::condition_variable mWorkReady, mOwnerReady;
   std::deque<std::function<void()>> mOwnerTasks;
   std::function<void(size_t)> mFunction;
   std::exception_ptr mError;
   size_t mNext{}, mCount{}, mRemaining{};
   bool mStop{};
   std::vector<std::thread> mThreads;
};
