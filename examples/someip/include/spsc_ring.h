/*
 * SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
 * SPDX-License-Identifier: MIT
 */

/**
 * @file spsc_ring.h
 * @brief Hand-over from a real-time thread to a normal helper thread.
 *
 * A real-time Job must not print, send or block. It fills one record and
 * pushes it here; a helper thread pops the record and does the output.
 * One thread pushes, one other thread pops. push() never blocks, never
 * allocates and makes no system call: when the ring is full the new record
 * is dropped and counted. There is no wake-up on purpose (a wake-up is a
 * system call in the real-time thread); the helper polls instead.
 */

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <type_traits>

/* Helper poll interval: adds at most this much delay to each hand-over. */
constexpr std::chrono::milliseconds SPSC_RING_POLL_INTERVAL{1};

template <typename T, uint32_t N = 64>
class SpscRing
{
    static_assert(std::is_trivially_copyable<T>::value,
                  "records are copied as plain bytes");
    static_assert(N != 0 && (N & (N - 1)) == 0, "capacity is a power of 2");

  public:
    using value_type = T;
    static constexpr uint32_t kCapacity = N;

    /* Producer thread only. false: ring full, record dropped and counted. */
    bool push(const T& rec)
    {
        const uint32_t head = head_.load(std::memory_order_relaxed);
        const uint32_t tail = tail_.load(std::memory_order_acquire);
        if (head - tail >= N) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        buf_[head % N] = rec;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    /* Consumer thread only. false: ring empty, *out unchanged. */
    bool pop(T* out)
    {
        const uint32_t tail = tail_.load(std::memory_order_relaxed);
        const uint32_t head = head_.load(std::memory_order_acquire);
        if (head == tail) return false;
        *out = buf_[tail % N];
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    /* Records lost because the ring was full. Any thread. */
    uint64_t dropped() const
    {
        return dropped_.load(std::memory_order_relaxed);
    }

  private:
    std::array<T, N> buf_{};
    std::atomic<uint32_t> head_{0}; /* next slot to write; producer owns */
    std::atomic<uint32_t> tail_{0}; /* next slot to read; consumer owns */
    std::atomic<uint64_t> dropped_{0};
};

/*
 * Helper thread loop: hands every record to @handle in push order and
 * returns once @stop is set and the ring is empty. @stop is read before
 * the drain, so a record pushed before the stop was set is never lost.
 */
template <typename Ring, typename Handle>
void spsc_drain_until_stopped(Ring& ring, const std::atomic<bool>& stop,
                              Handle handle)
{
    typename Ring::value_type rec{};
    for (;;) {
        const bool stopping = stop.load(std::memory_order_acquire);
        while (ring.pop(&rec)) handle(rec);
        if (stopping) return;
        std::this_thread::sleep_for(SPSC_RING_POLL_INTERVAL);
    }
}
