// Android NDK r27 (libc++ 18) has no std::atomic_ref (libc++ 19). A minimal one on the __atomic builtins, for
// building FEXCore for Android (ds-android). Included first in every C++ file (-include).
#pragma once
#ifdef __cplusplus
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <sched.h>

#if defined(__ANDROID__) && __ANDROID_API__ < 34
#include <dirent.h>
static inline ssize_t getdents64(int fd, void* buf, size_t n) { return syscall(SYS_getdents64, fd, buf, n); }
#endif

#if !defined(__cpp_lib_atomic_ref)
namespace std {
template<typename T>
struct atomic_ref {
  static_assert(std::is_trivially_copyable_v<T>);
  using value_type = T;
  static constexpr bool is_always_lock_free = sizeof(T) <= 16;
  static constexpr std::size_t required_alignment = alignof(T) > sizeof(T) ? alignof(T) : sizeof(T);

  explicit atomic_ref(T& r) noexcept : p(std::addressof(r)) {}
  atomic_ref(const atomic_ref&) noexcept = default;
  atomic_ref& operator=(const atomic_ref&) = delete;

  static constexpr int mo(std::memory_order m) {
    switch (m) {
    case std::memory_order_relaxed: return __ATOMIC_RELAXED;
    case std::memory_order_consume: return __ATOMIC_CONSUME;
    case std::memory_order_acquire: return __ATOMIC_ACQUIRE;
    case std::memory_order_release: return __ATOMIC_RELEASE;
    case std::memory_order_acq_rel: return __ATOMIC_ACQ_REL;
    default: return __ATOMIC_SEQ_CST;
    }
  }
  static constexpr int fail_mo(std::memory_order m) {
    return m == std::memory_order_acq_rel ? __ATOMIC_ACQUIRE : m == std::memory_order_release ? __ATOMIC_RELAXED : mo(m);
  }

  bool is_lock_free() const noexcept { return is_always_lock_free; }
  void store(T v, std::memory_order m = std::memory_order_seq_cst) const noexcept { __atomic_store(p, &v, mo(m)); }
  T load(std::memory_order m = std::memory_order_seq_cst) const noexcept {
    T r;
    __atomic_load(p, &r, mo(m));
    return r;
  }
  operator T() const noexcept { return load(); }
  T operator=(T v) const noexcept {
    store(v);
    return v;
  }
  T exchange(T v, std::memory_order m = std::memory_order_seq_cst) const noexcept {
    T r;
    __atomic_exchange(p, &v, &r, mo(m));
    return r;
  }
  bool compare_exchange_weak(T& e, T d, std::memory_order s, std::memory_order f) const noexcept {
    return __atomic_compare_exchange(p, &e, &d, true, mo(s), mo(f));
  }
  bool compare_exchange_strong(T& e, T d, std::memory_order s, std::memory_order f) const noexcept {
    return __atomic_compare_exchange(p, &e, &d, false, mo(s), mo(f));
  }
  bool compare_exchange_weak(T& e, T d, std::memory_order m = std::memory_order_seq_cst) const noexcept {
    return __atomic_compare_exchange(p, &e, &d, true, mo(m), fail_mo(m));
  }
  bool compare_exchange_strong(T& e, T d, std::memory_order m = std::memory_order_seq_cst) const noexcept {
    return __atomic_compare_exchange(p, &e, &d, false, mo(m), fail_mo(m));
  }
  template<typename U = T, typename = std::enable_if_t<std::is_integral_v<U>>>
  T fetch_add(T v, std::memory_order m = std::memory_order_seq_cst) const noexcept { return __atomic_fetch_add(p, v, mo(m)); }
  template<typename U = T, typename = std::enable_if_t<std::is_integral_v<U>>>
  T fetch_sub(T v, std::memory_order m = std::memory_order_seq_cst) const noexcept { return __atomic_fetch_sub(p, v, mo(m)); }
  template<typename U = T, typename = std::enable_if_t<std::is_integral_v<U>>>
  T fetch_and(T v, std::memory_order m = std::memory_order_seq_cst) const noexcept { return __atomic_fetch_and(p, v, mo(m)); }
  template<typename U = T, typename = std::enable_if_t<std::is_integral_v<U>>>
  T fetch_or(T v, std::memory_order m = std::memory_order_seq_cst) const noexcept { return __atomic_fetch_or(p, v, mo(m)); }
  template<typename U = T, typename = std::enable_if_t<std::is_integral_v<U>>>
  T fetch_xor(T v, std::memory_order m = std::memory_order_seq_cst) const noexcept { return __atomic_fetch_xor(p, v, mo(m)); }
  template<typename U = T, typename = std::enable_if_t<std::is_integral_v<U>>>
  T operator++() const noexcept { return fetch_add(1) + 1; }
  template<typename U = T, typename = std::enable_if_t<std::is_integral_v<U>>>
  T operator--() const noexcept { return fetch_sub(1) - 1; }
  template<typename U = T, typename = std::enable_if_t<std::is_integral_v<U>>>
  T operator+=(T v) const noexcept { return fetch_add(v) + v; }
  template<typename U = T, typename = std::enable_if_t<std::is_integral_v<U>>>
  T operator-=(T v) const noexcept { return fetch_sub(v) - v; }

  // C++20 wait / notify: a futex for 32-bit values, polling otherwise.
  void wait(T old, std::memory_order m = std::memory_order_seq_cst) const noexcept {
    while (true) {
      T cur = load(m);
      if (__builtin_memcmp(&cur, &old, sizeof(T)) != 0) return;
      if constexpr (sizeof(T) == 4) {
        uint32_t ov;
        __builtin_memcpy(&ov, &old, 4);
        syscall(SYS_futex, reinterpret_cast<uint32_t*>(p), FUTEX_WAIT_PRIVATE, ov, nullptr, nullptr, 0);
      } else {
        sched_yield();
      }
    }
  }
  void notify_one() const noexcept {
    if constexpr (sizeof(T) == 4) syscall(SYS_futex, reinterpret_cast<uint32_t*>(p), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  }
  void notify_all() const noexcept {
    if constexpr (sizeof(T) == 4) syscall(SYS_futex, reinterpret_cast<uint32_t*>(p), FUTEX_WAKE_PRIVATE, 0x7fffffff, nullptr, nullptr, 0);
  }

private:
  T* p;
};
} // namespace std
#endif
#endif
