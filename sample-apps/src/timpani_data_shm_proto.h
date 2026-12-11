// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#pragma once

#include <linux/futex.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "timpani_data_shm.h"

static inline uint64_t timpani_data_ld64(const volatile uint64_t* p)
{
    return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}

static inline uint32_t timpani_data_ld32(const volatile uint32_t* p)
{
    return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}

static inline void timpani_data_st64(volatile uint64_t* p, uint64_t value)
{
    __atomic_store_n(p, value, __ATOMIC_SEQ_CST);
}

static inline void timpani_data_st32(volatile uint32_t* p, uint32_t value)
{
    __atomic_store_n(p, value, __ATOMIC_SEQ_CST);
}

static inline int timpani_data_cas64(volatile uint64_t* p, uint64_t* expected,
                                     uint64_t desired)
{
    return __atomic_compare_exchange_n(p, expected, desired, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static inline int timpani_data_counter_ahead(uint32_t current, uint32_t cursor)
{
    const uint32_t delta = (uint32_t)(current - cursor);

    return delta != 0U && delta < 0x80000000U;
}

static inline uint32_t timpani_data_ready_sequence(uint64_t word)
{
    return (uint32_t)((word & (TIMPANI_DATA_READY_SEQUENCE_MASK
                               << TIMPANI_DATA_READY_SEQUENCE_SHIFT)) >>
                      TIMPANI_DATA_READY_SEQUENCE_SHIFT);
}

static inline uint32_t timpani_data_source_state(uint64_t word)
{
    return (uint32_t)(word & TIMPANI_DATA_SOURCE_STATE_MASK);
}

static inline uint64_t timpani_data_source_word(uint32_t token, uint32_t state)
{
    return ((uint64_t)token << TIMPANI_DATA_READY_SEQUENCE_SHIFT) |
           TIMPANI_DATA_SOURCE_HAS_TOKEN | state;
}

static inline int timpani_data_source_has_token(uint64_t word)
{
    return (word & TIMPANI_DATA_SOURCE_HAS_TOKEN) != 0ULL;
}

static inline int timpani_data_commit_enter(struct timpani_data_shm* shm)
{
    uint32_t word = timpani_data_ld32(&shm->header.publication_guard);

    for (;;) {
        uint32_t active;

        if ((word & TIMPANI_DATA_PUB_WRITER_PENDING) != 0U) return -1;
        active = word & TIMPANI_DATA_PUB_ACTIVE_MASK;
        if (active == TIMPANI_DATA_PUB_ACTIVE_MASK) return -1;
        if (__atomic_compare_exchange_n(&shm->header.publication_guard, &word,
                                        word + 1U, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST))
            return 0;
    }
}

static inline void timpani_data_wake(uint32_t* word, int count);

static inline void timpani_data_commit_exit(struct timpani_data_shm* shm)
{
    uint32_t previous = __atomic_fetch_sub(&shm->header.publication_guard, 1U,
                                           __ATOMIC_SEQ_CST);
    const uint32_t active = previous & TIMPANI_DATA_PUB_ACTIVE_MASK;

    if (active == 1U && (previous & TIMPANI_DATA_PUB_WRITER_PENDING) != 0U) {
        timpani_data_wake(&shm->header.publication_guard, 1);
    }
}

static inline void timpani_data_wake(uint32_t* word, int count)
{
    const int rc =
        (int)syscall(SYS_futex, word, FUTEX_WAKE, count, NULL, NULL, 0);
    (void)rc;
}
