#ifndef __SAFEVAR_H
#define __SAFEVAR_H

// Simple thread-safe helpers for AML mods (C++14+).
// No need to know std::atomic or std::mutex - just pick what you need:
//
//   SafeVar<T>   - A single thread-safe variable (bool, int, float, std::string, structs, vectors).
//                  Automatically lock-free for simple types, auto-locked for strings/structs.
//   SafeQueue<T> - Pass multiple items/results from worker threads to your game loop safely.
//   SafeLock     - Protect a whole block of code with LOCK_SCOPE(g_Lock);
//   SafeSignal   - Check or wait until a background task finishes.
//
// IMPORTANT RULES WHEN USING THREADS / DownloadFile CALLBACKS:
//   1. Variables used inside a callback MUST be static/global (or heap-allocated),
//      NEVER local variables inside OnModLoad() - locals get destroyed before the download ends!
//   2. NEVER call SafeSignal::Wait() on the main/UI/game thread for a download (causes freeze/ANR).
//      Instead, check if(g_bDone.Take()) or while(g_Queue.Pop(item)) inside your game loop.
//   3. For text, use SafeVar<std::string> (NOT SafeVar<const char*>).
//
// Example 1 (single download):
//   static SafeVar<bool>        g_bDone = false;
//   static SafeVar<int>         g_nCode = 0;
//   static SafeVar<std::string> g_sPath;
//
//   ON_MOD_LOAD()
//   {
//       aml->DownloadFile(url, "/path/file.bin", [](bool ok, int code, void*)
//       {
//           g_nCode = code;
//           if(ok) g_sPath = "/path/file.bin";
//           g_bDone = true;
//       });
//   }
//
//   void OnGameFrame()
//   {
//       if(g_bDone.Take()) // Runs once, automatically resets g_bDone back to false
//       {
//           int code = g_nCode;
//           std::string path = g_sPath.Get();
//       }
//   }
//
// Example 2 (multiple downloads -> game loop):
//   struct DlResult { bool ok; int code; std::string path; };
//   static SafeQueue<DlResult> g_Finished;
//
//   // In callback:  g_Finished.Push({ ok, code, path });
//   // In game loop: DlResult r; while(g_Finished.Pop(r)) { ... }

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdint.h>
#include <type_traits>
#include <utility>

#define __SAFEVAR_CAT(a, b) a##b
#define __SAFEVAR_CAT2(a, b) __SAFEVAR_CAT(a, b)

// Locks a SafeLock (or std::mutex) until the end of the current { ... } block
#define LOCK_SCOPE(lockObj) std::lock_guard<typename std::remove_reference<decltype(lockObj)>::type> __SAFEVAR_CAT2(__slock_, __COUNTER__)(lockObj)

class SafeLock
{
public:
    SafeLock() = default;
    SafeLock(const SafeLock&) = delete;
    SafeLock& operator=(const SafeLock&) = delete;

    inline void Lock()     { m_mtx.lock(); }
    inline bool TryLock()  { return m_mtx.try_lock(); }
    inline void Unlock()   { m_mtx.unlock(); }

    // For LOCK_SCOPE / std::lock_guard
    inline void lock()     { m_mtx.lock(); }
    inline bool try_lock() { return m_mtx.try_lock(); }
    inline void unlock()   { m_mtx.unlock(); }

private:
    std::mutex m_mtx;
};

template<typename T, bool UseAtomic = ((std::is_arithmetic<T>::value || std::is_pointer<T>::value || std::is_enum<T>::value) && sizeof(T) <= sizeof(void*))>
class SafeVar;

// Lock-free version (automatically selected for bool, int, float, pointers, small enums)
template<typename T>
class SafeVar<T, true>
{
public:
    SafeVar() noexcept : m_val(T()) {}
    SafeVar(T val) noexcept : m_val(val) {}
    SafeVar(const SafeVar& o) noexcept : m_val(o.Get()) {}

    inline T Get() const noexcept { return m_val.load(std::memory_order_acquire); }
    inline void Set(T val) noexcept { m_val.store(val, std::memory_order_release); }
    // Reads the current value and resets it (default: false / 0 / NULL)
    inline T Take(T resetTo = T()) noexcept { return m_val.exchange(resetTo, std::memory_order_acq_rel); }

    inline operator T() const noexcept { return Get(); }
    inline SafeVar& operator=(T val) noexcept { Set(val); return *this; }
    inline SafeVar& operator=(const SafeVar& o) noexcept { Set(o.Get()); return *this; }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator++() noexcept { return m_val.fetch_add(1, std::memory_order_acq_rel) + 1; }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator++(int) noexcept { return m_val.fetch_add(1, std::memory_order_acq_rel); }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator--() noexcept { return m_val.fetch_sub(1, std::memory_order_acq_rel) - 1; }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator--(int) noexcept { return m_val.fetch_sub(1, std::memory_order_acq_rel); }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator+=(T delta) noexcept { return m_val.fetch_add(delta, std::memory_order_acq_rel) + delta; }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator-=(T delta) noexcept { return m_val.fetch_sub(delta, std::memory_order_acq_rel) - delta; }

private:
    std::atomic<T> m_val;
};

// Auto-locked version (automatically selected for std::string, std::vector, structs, 64-bit ints on 32-bit ARM)
template<typename T>
class SafeVar<T, false>
{
public:
    SafeVar() : m_val() {}
    SafeVar(const T& val) : m_val(val) {}
    SafeVar(T&& val) : m_val(std::move(val)) {}
    SafeVar(const SafeVar& o) : m_val(o.Get()) {}

    template<typename U, typename std::enable_if<
        !std::is_same<typename std::decay<U>::type, SafeVar>::value &&
        std::is_convertible<U, T>::value, int>::type = 0>
    SafeVar(U&& val) : m_val(std::forward<U>(val)) {}

    inline T Get() const
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_val;
    }
    inline void Set(const T& val)
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_val = val;
    }
    inline void Set(T&& val)
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_val = std::move(val);
    }
    // Moves the current value out and resets it (default: empty string / empty vector / zeroed struct)
    inline T Take(T resetTo = T())
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        T prev = std::move(m_val);
        m_val = std::move(resetTo);
        return prev;
    }

    inline operator T() const { return Get(); }
    inline SafeVar& operator=(const T& val) { Set(val); return *this; }
    inline SafeVar& operator=(T&& val) { Set(std::move(val)); return *this; }
    inline SafeVar& operator=(const SafeVar& o)
    {
        if(this != &o) Set(o.Get());
        return *this;
    }

    template<typename U, typename std::enable_if<
        !std::is_same<typename std::decay<U>::type, SafeVar>::value &&
        std::is_assignable<T&, U>::value, int>::type = 0>
    inline SafeVar& operator=(U&& val)
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_val = std::forward<U>(val);
        return *this;
    }

    // Safely edit a struct/string/vector in place: g_Data.Modify([](auto& d) { d.x = 1; });
    template<typename F>
    inline decltype(auto) Modify(F&& fn)
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        return fn(m_val);
    }
    template<typename F>
    inline decltype(auto) Read(F&& fn) const
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        return fn(m_val);
    }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator++() { std::lock_guard<std::mutex> lock(m_mtx); return ++m_val; }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator++(int) { std::lock_guard<std::mutex> lock(m_mtx); return m_val++; }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator--() { std::lock_guard<std::mutex> lock(m_mtx); return --m_val; }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator--(int) { std::lock_guard<std::mutex> lock(m_mtx); return m_val--; }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator+=(T delta) { std::lock_guard<std::mutex> lock(m_mtx); m_val += delta; return m_val; }

    template<typename U = T, typename std::enable_if<std::is_integral<U>::value && !std::is_same<U, bool>::value, int>::type = 0>
    inline T operator-=(T delta) { std::lock_guard<std::mutex> lock(m_mtx); m_val -= delta; return m_val; }

private:
    mutable std::mutex m_mtx;
    T m_val;
};

template<typename T>
class SafeQueue
{
public:
    SafeQueue() = default;
    SafeQueue(const SafeQueue&) = delete;
    SafeQueue& operator=(const SafeQueue&) = delete;

    inline void Push(const T& item)
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_items.push_back(item);
    }
    inline void Push(T&& item)
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_items.push_back(std::move(item));
    }
    inline bool Pop(T& out)
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        if(m_items.empty()) return false;
        out = std::move(m_items.front());
        m_items.pop_front();
        return true;
    }
    inline bool HasItems() const
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        return !m_items.empty();
    }
    inline bool Empty() const { return !HasItems(); }
    inline size_t Size() const
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_items.size();
    }
    inline void Clear()
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_items.clear();
    }

private:
    mutable std::mutex m_mtx;
    std::deque<T> m_items;
};

class SafeSignal
{
public:
    explicit SafeSignal(bool signaled = false) : m_signaled(signaled) {}
    SafeSignal(const SafeSignal&) = delete;
    SafeSignal& operator=(const SafeSignal&) = delete;

    inline void Signal()
    {
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_signaled = true;
        }
        m_cv.notify_all();
    }
    inline void Reset()
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_signaled = false;
    }
    inline bool IsSignaled() const
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_signaled;
    }
    // Returns true once if signaled, and resets it back to false
    inline bool Take()
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        bool prev = m_signaled;
        m_signaled = false;
        return prev;
    }
    inline operator bool() const { return IsSignaled(); }

    // Only call Wait/WaitFor on background threads (never on the UI/game thread!)
    inline void Wait()
    {
        std::unique_lock<std::mutex> lock(m_mtx);
        m_cv.wait(lock, [this]() { return m_signaled; });
    }
    inline bool WaitFor(uint32_t timeoutMs)
    {
        std::unique_lock<std::mutex> lock(m_mtx);
        return m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this]() { return m_signaled; });
    }

private:
    mutable std::mutex m_mtx;
    std::condition_variable m_cv;
    bool m_signaled;
};

#endif // __SAFEVAR_H
