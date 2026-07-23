// Copyright (c) 2026 The Chromium Embedded Framework Authors.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "libcef/browser/osr/accelerated_frame_lease_state.h"

#include <atomic>
#include <cassert>
#include <random>
#include <thread>
#include <utility>
#include <vector>

namespace {

class CountingReleaser {
 public:
  explicit CountingReleaser(std::atomic<int>* calls) : calls_(calls) {}

  CountingReleaser(CountingReleaser&&) = default;
  CountingReleaser& operator=(CountingReleaser&&) = default;

  void Run() && { calls_->fetch_add(1, std::memory_order_relaxed); }

 private:
  std::atomic<int>* calls_;
};

void ReleasesExactlyOnce() {
  std::atomic<int> calls = 0;
  CefAcceleratedFrameLeaseState<CountingReleaser> state{
      CountingReleaser(&calls)};

  assert(!state.is_released());
  assert(state.Release());
  assert(state.is_released());
  assert(!state.Release());
  assert(calls.load(std::memory_order_relaxed) == 1);
}

void ConcurrentReleaseHasOneWinner() {
  std::atomic<int> calls = 0;
  CefAcceleratedFrameLeaseState<CountingReleaser> state{
      CountingReleaser(&calls)};
  std::atomic<int> winners = 0;
  std::vector<std::thread> threads;

  for (int index = 0; index < 32; ++index) {
    threads.emplace_back([&state, &winners]() {
      if (state.Release()) {
        winners.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  assert(winners.load(std::memory_order_relaxed) == 1);
  assert(calls.load(std::memory_order_relaxed) == 1);
}

void AdmissionIsBoundedAndDrains() {
  CefAcceleratedFrameLeaseAdmissionState admission(3);

  assert(admission.TryAcquire());
  assert(admission.TryAcquire());
  assert(admission.TryAcquire());
  assert(!admission.TryAcquire());
  assert(admission.outstanding() == 3);

  assert(admission.Release());
  assert(admission.TryAcquire());
  assert(admission.outstanding() == 3);

  assert(admission.Release());
  assert(admission.Release());
  assert(admission.Release());
  assert(!admission.Release());
  assert(admission.outstanding() == 0);
}

void StoppedAdmissionRejectsNewFramesButExistingFramesDrain() {
  CefAcceleratedFrameLeaseAdmissionState admission(3);

  assert(admission.TryAcquire());
  admission.StopAccepting();
  assert(!admission.TryAcquire());
  assert(admission.Release());
  assert(admission.outstanding() == 0);
}

void ConcurrentAdmissionNeverExceedsLimit() {
  constexpr int kMaximumOutstanding = 3;
  constexpr int kThreadCount = 16;
  constexpr int kAttemptsPerThread = 10000;
  CefAcceleratedFrameLeaseAdmissionState admission(kMaximumOutstanding);
  std::atomic<int> active = 0;
  std::atomic<int> maximum_seen = 0;
  std::vector<std::thread> threads;

  for (int thread_index = 0; thread_index < kThreadCount; ++thread_index) {
    threads.emplace_back([&]() {
      for (int attempt = 0; attempt < kAttemptsPerThread; ++attempt) {
        if (!admission.TryAcquire()) {
          std::this_thread::yield();
          continue;
        }
        const int now = active.fetch_add(1, std::memory_order_acq_rel) + 1;
        int observed = maximum_seen.load(std::memory_order_acquire);
        while (observed < now &&
               !maximum_seen.compare_exchange_weak(
                   observed, now, std::memory_order_acq_rel,
                   std::memory_order_acquire)) {
        }
        assert(now <= kMaximumOutstanding);
        std::this_thread::yield();
        active.fetch_sub(1, std::memory_order_acq_rel);
        assert(admission.Release());
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  assert(active.load(std::memory_order_acquire) == 0);
  assert(admission.outstanding() == 0);
  assert(maximum_seen.load(std::memory_order_acquire) <=
         kMaximumOutstanding);
}

void RandomizedAdmissionModelMatchesFor100000Transitions() {
  constexpr uint32_t kMaximumOutstanding = 3;
  constexpr int kTransitions = 100000;
  CefAcceleratedFrameLeaseAdmissionState admission(kMaximumOutstanding);
  std::mt19937 random(0xCEFu);
  uint32_t expected = 0;

  for (int transition = 0; transition < kTransitions; ++transition) {
    if ((random() & 1u) == 0u) {
      const bool acquired = admission.TryAcquire();
      assert(acquired == (expected < kMaximumOutstanding));
      if (acquired) {
        ++expected;
      }
    } else {
      const bool released = admission.Release();
      assert(released == (expected > 0));
      if (released) {
        --expected;
      }
    }
    assert(admission.outstanding() == expected);
  }

  admission.StopAccepting();
  for (int attempt = 0; attempt < 1000; ++attempt) {
    assert(!admission.TryAcquire());
  }
  while (expected > 0) {
    assert(admission.Release());
    --expected;
  }
  assert(admission.outstanding() == 0);
}

}  // namespace

int main() {
  ReleasesExactlyOnce();
  ConcurrentReleaseHasOneWinner();
  AdmissionIsBoundedAndDrains();
  StoppedAdmissionRejectsNewFramesButExistingFramesDrain();
  ConcurrentAdmissionNeverExceedsLimit();
  RandomizedAdmissionModelMatchesFor100000Transitions();
  return 0;
}
