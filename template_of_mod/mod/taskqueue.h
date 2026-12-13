#ifndef __TASKQUEUE_H
#define __TASKQUEUE_H

// Simple, fast thread-safe task queue for the game/render thread (C++14+).
// Push lambdas from any worker/UI thread, then drain them in your game loop hook.
//
// Locking model:
//   - Empty-frame checks and all counters are lock-free.
//   - Run*() locks only to swap/move tasks out, unlocks, then executes them.
//
// IMPORTANT:
//   Capture values BY VALUE [=] (use std::string, not a local char[] / const char* pointer)
//   so nothing dangles before the task runs on the game thread.
//
// Example:
//   static TaskQueue g_Tasks;
//   static const char* g_szPath = "/sdcard/Android/data/.../skin.bin";
//
//   ON_MOD_LOAD()
//   {
//       aml->DownloadFile(url, g_szPath, [](bool ok, int code, void*)
//       {
//           g_Tasks.Push([ok, code]()
//           {
//               if(ok) LoadMyTexture(g_szPath);
//               else   aml->ShowToast(false, "Download failed (%d)", code);
//           });
//       });
//   }
//
//   void OnGameFrame()
//   {
//       g_Tasks.RunAll();          // Run everything queued
//       // or: g_Tasks.RunCount(4);    // Run up to 4 tasks
//       // or: g_Tasks.RunPercent(25); // Run 25% of queued tasks
//   }

#include <atomic>
#include <functional>
#include <mutex>
#include <stddef.h>
#include <utility>
#include <vector>

class TaskQueue
{
public:
    TaskQueue() : m_head(0), m_pending(0), m_totalPushed(0), m_totalRan(0), m_lastRun(0) {}
    TaskQueue(const TaskQueue&) = delete;
    TaskQueue& operator=(const TaskQueue&) = delete;

    template<typename Fn>
    inline void Push(Fn&& fn)
    {
        std::function<void()> task(std::forward<Fn>(fn));
        if(!task) return;

        std::lock_guard<std::mutex> lock(m_mtx);
        m_tasks.push_back(std::move(task));
        m_pending.store(m_tasks.size() - m_head, std::memory_order_release);
        m_totalPushed.store(m_totalPushed.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    // Runs all currently queued tasks (O(1) swap under lock, unlocks, then runs).
    inline size_t RunAll()
    {
        return RunCount((size_t)-1);
    }

    // Runs at most one queued task.
    inline bool RunOne()
    {
        if(m_pending.load(std::memory_order_acquire) == 0)
        {
            SetLastRun(0);
            return false;
        }

        std::function<void()> task;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            if(m_head >= m_tasks.size())
            {
                m_pending.store(0, std::memory_order_release);
                SetLastRun(0);
                return false;
            }
            task = std::move(m_tasks[m_head++]);
            CompactIfNeeded();
            m_pending.store(m_tasks.size() - m_head, std::memory_order_release);
        }

        task();
        m_totalRan.fetch_add(1, std::memory_order_release);
        SetLastRun(1);
        return true;
    }

    // Runs up to "maxCount" queued tasks (locks once to swap/move batch, unlocks, then runs).
    inline size_t RunCount(size_t maxCount)
    {
        if(maxCount == 0 || m_pending.load(std::memory_order_acquire) == 0)
        {
            SetLastRun(0);
            return 0;
        }
        if(maxCount == 1) return RunOne() ? 1 : 0;

        std::vector<std::function<void()>> batch;
        size_t startIdx = 0;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            if(ExtractLocked(maxCount, batch, startIdx) == 0)
            {
                SetLastRun(0);
                return 0;
            }
        }
        return ExecuteBatch(batch, startIdx);
    }

    // Runs a percentage (0.0 - 100.0) of queued tasks (at least 1 when > 0% and non-empty).
    inline size_t RunPercent(float percent)
    {
        if(!(percent > 0.0f) || m_pending.load(std::memory_order_acquire) == 0)
        {
            SetLastRun(0);
            return 0;
        }
        if(percent >= 100.0f) return RunAll();

        std::vector<std::function<void()>> batch;
        size_t startIdx = 0;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            size_t avail = m_tasks.size() - m_head;
            if(avail == 0)
            {
                m_pending.store(0, std::memory_order_release);
                SetLastRun(0);
                return 0;
            }

            double exact = (double)avail * (double)percent / 100.0;
            size_t take = (size_t)exact;
            if((double)take < exact) ++take;
            if(take < 1) take = 1;

            ExtractLocked(take, batch, startIdx);
        }
        return ExecuteBatch(batch, startIdx);
    }

    // Lock-free counters
    inline size_t Count() const        { return m_pending.load(std::memory_order_acquire); }
    inline bool   HasTasks() const     { return Count() > 0; }
    inline bool   Empty() const        { return Count() == 0; }
    inline size_t TotalPushed() const  { return m_totalPushed.load(std::memory_order_acquire); }
    inline size_t TotalRan() const     { return m_totalRan.load(std::memory_order_acquire); }
    inline size_t LastRunCount() const { return m_lastRun.load(std::memory_order_relaxed); }

    // 0.0f to 1.0f completion ratio (1.0f when nothing is pending/pushed).
    inline float Progress() const
    {
        size_t pushed = m_totalPushed.load(std::memory_order_acquire);
        if(pushed == 0) return 1.0f;
        size_t ran = m_totalRan.load(std::memory_order_acquire);
        return (ran >= pushed) ? 1.0f : ((float)ran / (float)pushed);
    }

    inline void ResetStats()
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_totalPushed.store(m_tasks.size() - m_head, std::memory_order_release);
        m_totalRan.store(0, std::memory_order_release);
        m_lastRun.store(0, std::memory_order_relaxed);
    }

    // Drops all queued tasks safely (destroys captured objects outside the lock).
    inline void Clear()
    {
        if(m_pending.load(std::memory_order_acquire) == 0) return;

        std::vector<std::function<void()>> dead;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            size_t dropped = m_tasks.size() - m_head;
            if(dropped == 0)
            {
                m_pending.store(0, std::memory_order_release);
                return;
            }
            dead.swap(m_tasks);
            m_head = 0;
            m_pending.store(0, std::memory_order_release);

            size_t pushed = m_totalPushed.load(std::memory_order_relaxed);
            m_totalPushed.store((pushed > dropped) ? (pushed - dropped) : 0, std::memory_order_release);
        }
    }

private:
    inline void SetLastRun(size_t n)
    {
        if(m_lastRun.load(std::memory_order_relaxed) != n)
            m_lastRun.store(n, std::memory_order_relaxed);
    }

    inline void CompactIfNeeded()
    {
        if(m_head == m_tasks.size())
        {
            m_tasks.clear();
            m_head = 0;
        }
        else if(m_head >= 64 && m_head * 2 >= m_tasks.size())
        {
            size_t remain = m_tasks.size() - m_head;
            for(size_t i = 0; i < remain; ++i)
                m_tasks[i] = std::move(m_tasks[m_head + i]);
            m_tasks.resize(remain);
            m_head = 0;
        }
    }

    inline size_t ExtractLocked(size_t maxCount, std::vector<std::function<void()>>& batch, size_t& startIdx)
    {
        size_t avail = m_tasks.size() - m_head;
        if(avail == 0)
        {
            m_pending.store(0, std::memory_order_release);
            return 0;
        }

        if(maxCount >= avail)
        {
            batch.swap(m_tasks);
            startIdx = m_head;
            m_head = 0;
            m_pending.store(0, std::memory_order_release);
            return avail;
        }

        batch.reserve(maxCount);
        for(size_t i = 0; i < maxCount; ++i)
            batch.push_back(std::move(m_tasks[m_head + i]));
        m_head += maxCount;
        CompactIfNeeded();
        m_pending.store(m_tasks.size() - m_head, std::memory_order_release);
        startIdx = 0;
        return maxCount;
    }

    inline size_t ExecuteBatch(std::vector<std::function<void()>>& batch, size_t startIdx)
    {
        size_t count = batch.size() - startIdx;
        for(size_t i = startIdx; i < batch.size(); ++i)
        {
            std::function<void()> task = std::move(batch[i]);
            task();
            m_totalRan.fetch_add(1, std::memory_order_release);
        }
        SetLastRun(count);
        return count;
    }

    mutable std::mutex m_mtx;
    std::vector<std::function<void()>> m_tasks;
    size_t m_head;
    std::atomic<size_t> m_pending;
    std::atomic<size_t> m_totalPushed;
    std::atomic<size_t> m_totalRan;
    std::atomic<size_t> m_lastRun;
};

#endif // __TASKQUEUE_H
