// Copyright (c) 2026 The Chromium Embedded Framework Authors.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CEF_LIBCEF_BROWSER_OSR_ACCELERATED_FRAME_LEASE_STATE_H_
#define CEF_LIBCEF_BROWSER_OSR_ACCELERATED_FRAME_LEASE_STATE_H_
#pragma once

#include <atomic>
#include <cstdint>
#include <utility>

// Lock-free admission state for a bounded set of frame leases. StopAccepting()
// is linearized with TryAcquire(): after its atomic stop transition wins, no
// later acquisition can succeed, while existing leases can still drain.
class CefAcceleratedFrameLeaseAdmissionState {
 public:
  explicit CefAcceleratedFrameLeaseAdmissionState(
      uint32_t maximum_outstanding)
      : maximum_outstanding_(maximum_outstanding) {}

  CefAcceleratedFrameLeaseAdmissionState(
      const CefAcceleratedFrameLeaseAdmissionState&) = delete;
  CefAcceleratedFrameLeaseAdmissionState& operator=(
      const CefAcceleratedFrameLeaseAdmissionState&) = delete;

  bool TryAcquire() {
    uint32_t state = state_.load(std::memory_order_acquire);
    while ((state & kStopped) == 0 &&
           OutstandingFromState(state) < maximum_outstanding_) {
      if (state_.compare_exchange_weak(state, state + 1,
                                       std::memory_order_acq_rel,
                                       std::memory_order_acquire)) {
        return true;
      }
    }
    return false;
  }

  bool Release() {
    uint32_t state = state_.load(std::memory_order_acquire);
    while (OutstandingFromState(state) > 0) {
      if (state_.compare_exchange_weak(state, state - 1,
                                       std::memory_order_acq_rel,
                                       std::memory_order_acquire)) {
        return true;
      }
    }
    return false;
  }

  void StopAccepting() {
    state_.fetch_or(kStopped, std::memory_order_acq_rel);
  }

  uint32_t outstanding() const {
    return OutstandingFromState(state_.load(std::memory_order_acquire));
  }

 private:
  static constexpr uint32_t kStopped = uint32_t{1} << 31;

  static uint32_t OutstandingFromState(uint32_t state) {
    return state & ~kStopped;
  }

  const uint32_t maximum_outstanding_;
  std::atomic<uint32_t> state_{0};
};

// Thread-safe exactly-once terminal state for an accelerated frame lease.
//
// Releaser must be move-only or copyable and expose `void Run() &&`. The first
// Release() caller owns and invokes it; later callers are no-ops. Sequence
// dispatch, if required by the underlying resource, belongs inside Releaser.
template <typename Releaser>
class CefAcceleratedFrameLeaseState {
 public:
  explicit CefAcceleratedFrameLeaseState(Releaser releaser)
      : releaser_(std::move(releaser)) {}

  CefAcceleratedFrameLeaseState(const CefAcceleratedFrameLeaseState&) = delete;
  CefAcceleratedFrameLeaseState& operator=(
      const CefAcceleratedFrameLeaseState&) = delete;

  bool Release() {
    bool expected = false;
    if (!released_.compare_exchange_strong(expected, true,
                                           std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
      return false;
    }

    std::move(releaser_).Run();
    return true;
  }

  bool is_released() const { return released_.load(std::memory_order_acquire); }

 private:
  std::atomic<bool> released_{false};
  Releaser releaser_;
};

#endif  // CEF_LIBCEF_BROWSER_OSR_ACCELERATED_FRAME_LEASE_STATE_H_
