#pragma once

#include <cassert>
#include <condition_variable>
#include <mutex>

// Clang Thread Safety Analysis macros (zero runtime cost; enforced at compile time with -Wthread-safety).
#if defined(__clang__) && !defined(SWIG)
#define FC_THREAD_ANNOTATION_ATTRIBUTE__(x) __attribute__((x))
#else
#define FC_THREAD_ANNOTATION_ATTRIBUTE__(x)
#endif

#define FC_CAPABILITY(x) FC_THREAD_ANNOTATION_ATTRIBUTE__(capability(x))
#define FC_SCOPED_CAPABILITY FC_THREAD_ANNOTATION_ATTRIBUTE__(scoped_lockable)
#define FC_GUARDED_BY(x) FC_THREAD_ANNOTATION_ATTRIBUTE__(guarded_by(x))
#define FC_PT_GUARDED_BY(x) FC_THREAD_ANNOTATION_ATTRIBUTE__(pt_guarded_by(x))
#define FC_REQUIRES(...) FC_THREAD_ANNOTATION_ATTRIBUTE__(requires_capability(__VA_ARGS__))
#define FC_ACQUIRE(...) FC_THREAD_ANNOTATION_ATTRIBUTE__(acquire_capability(__VA_ARGS__))
#define FC_RELEASE(...) FC_THREAD_ANNOTATION_ATTRIBUTE__(release_capability(__VA_ARGS__))
#define FC_EXCLUDES(...) FC_THREAD_ANNOTATION_ATTRIBUTE__(locks_excluded(__VA_ARGS__))
#define FC_NO_THREAD_SAFETY_ANALYSIS FC_THREAD_ANNOTATION_ATTRIBUTE__(no_thread_safety_analysis)

// TigerStyle paired precondition / postcondition assertion.
#define FC_ASSERT(cond) assert(cond)

namespace worklets {

/// Thin std::mutex wrapper annotated with Clang's capability("mutex") so -Wthread-safety
/// works portably across AppleClang, LLVM, and Android NDK libc++.
class FC_CAPABILITY("mutex") Mutex {
 public:
  Mutex() = default;
  Mutex(const Mutex &) = delete;
  Mutex &operator=(const Mutex &) = delete;

  void lock() FC_ACQUIRE() { mu_.lock(); }
  void unlock() FC_RELEASE() { mu_.unlock(); }
  bool try_lock() { return mu_.try_lock(); }

  std::mutex &native() noexcept { return mu_; }

 private:
  std::mutex mu_;
};

/// Scoped lock for worklets::Mutex recognized by Clang Thread Safety Analysis.
class FC_SCOPED_CAPABILITY MutexLock {
 public:
  explicit MutexLock(Mutex &mu) FC_ACQUIRE(mu) : mu_(mu) { mu_.lock(); }
  ~MutexLock() FC_RELEASE() { mu_.unlock(); }

  MutexLock(const MutexLock &) = delete;
  MutexLock &operator=(const MutexLock &) = delete;

 private:
  Mutex &mu_;
};

} // namespace worklets
