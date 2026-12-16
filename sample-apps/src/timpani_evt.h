// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#pragma once

/*
 * libtimpani_evt: explicit Event connection of an L2 (CBS) worker
 * (feature 008, LLD-008 §6.1 with the prefix timpani_evt_).
 *
 * A poster hands one Event to a source with timpani_evt_post(). The worker
 * thread of that source (its thread name is the task_id) takes the oldest
 * Event with timpani_evt_wait(), which starts its Job, and ends the Job with
 * timpani_evt_done(). An accepted Event has a fixed absolute deadline
 * t_arr + D, where D is the deadline the daemon published for the source;
 * timpani-n monitors it. The library does not decide deadline misses on its
 * own except in done(), where a late end is recorded as a miss.
 *
 * The library uses its own POSIX shared memory object /timpani_evt, created
 * by timpani-n. Its activation path uses only /timpani_evt; init/wait perform
 * a read-only 011/009 probe solely to reject Phase 0 same-Task mixed use.
 */

#include <stdint.h>

#ifdef __cplusplus
#define TIMPANI_EVT_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define TIMPANI_EVT_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

/* Inline payload bytes per Event. Part of the ABI. */
#define TIMPANI_EVT_PAYLOAD_MAX 64U

/*
 * Return codes. A post that returns a negative value created nothing.
 * E_INACTIVE: source not active (not registered, worker not bound yet,
 *             removed, daemon down, object missing) or the Job was closed
 *             by TIMPANI.
 * E_FULL:     queue full (rejected, counted as overflow), or the handle
 *             table is full (open).
 * E_INVAL:    bad argument: len > PAYLOAD_MAX, t_arr in the future or
 *             earlier than the previous arrival, bad task_id or handle,
 *             bad outcome.
 * E_STATE:    wait while a Job is open, or done with no open Job.
 */
#define TIMPANI_EVT_E_INACTIVE (-1)
#define TIMPANI_EVT_E_FULL (-2)
#define TIMPANI_EVT_E_INVAL (-3)
#define TIMPANI_EVT_E_STATE (-4)

/* Outcome of a Job, given to timpani_evt_done(). */
enum { TIMPANI_EVT_COMPLETED = 0, TIMPANI_EVT_DISCARDED = 1 };

/* Source handle: >= 0 on success, < 0 (an error code) on failure. */
typedef int timpani_evt_t;

/* Identity of an accepted Event: registration generation and sequence. */
struct timpani_evt_id {
    uint64_t gen;
    uint32_t seq;
};

/* One Event as handed to the worker by timpani_evt_wait(). 96 bytes. */
struct timpani_evt_event {
    uint64_t gen;           /* registration generation at acceptance */
    uint32_t seq;           /* sequence number within the source */
    uint32_t len;           /* payload bytes, <= TIMPANI_EVT_PAYLOAD_MAX */
    uint64_t t_arr_ns;      /* arrival time, CLOCK_MONOTONIC */
    uint64_t t_deadline_ns; /* absolute deadline t_arr + D, CLOCK_MONOTONIC */
    uint8_t payload[TIMPANI_EVT_PAYLOAD_MAX];
};

TIMPANI_EVT_STATIC_ASSERT(sizeof(struct timpani_evt_event) == 96,
                          "the public Event struct is 96 bytes (ABI)");

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Process attach. Non-RT. Maps /timpani_evt read-write (or maps it again
 * when the daemon replaced the object) and resolves the calling thread's
 * slot by its thread name (= task_id). The worker thread calls it after its
 * name is set and again whenever wait returns TIMPANI_EVT_E_INACTIVE.
 * When the object is missing, too small or of another magic or version,
 * nothing is mapped and later calls return TIMPANI_EVT_E_INACTIVE.
 */
void timpani_evt_init(void);
void timpani_evt_refresh_protocol_probe(void);

/*
 * Non-RT. Resolves the handle for @task_id (1..15 bytes) in the per-process
 * table (16 entries) and attaches to the object if it exists. The handle
 * works before the source is registered: posts return TIMPANI_EVT_E_INACTIVE
 * until it is active. Opening the same task_id again returns the same
 * handle. Returns TIMPANI_EVT_E_INVAL for a bad task_id and
 * TIMPANI_EVT_E_FULL when the table is full.
 */
timpani_evt_t timpani_evt_open(const char* task_id);

/*
 * Post one Event. 0: accepted. The Event exists, has the identity
 * (gen, seq) and the deadline t_arr + D, and is monitored.
 * Negative: nothing was created (TIMPANI_EVT_E_FULL is counted as overflow;
 * TIMPANI_EVT_E_INACTIVE after the arrival was counted is counted as
 * revoked). @t_arr_ns == 0 means "now" (CLOCK_MONOTONIC read in the call);
 * any other value must be CLOCK_MONOTONIC, not in the future and not
 * earlier than the previous arrival of the source. An arrival closer to the
 * previous one than the source's minimum inter-arrival time is counted as
 * an MIT violation and still accepted. @id_out may be NULL.
 * Only one posting context at a time may post to one source. A post right
 * after the worker is bound may return TIMPANI_EVT_E_INACTIVE until the
 * daemon activates the source. "Monitored" holds only while the daemon that
 * created the mapped object runs: after a daemon restart, a process that
 * has not called timpani_evt_init() again keeps posting into the old,
 * unmonitored object (P1 limit: no closing sweep of an old object).
 */
int timpani_evt_post(timpani_evt_t src, uint64_t t_arr_ns, const void* payload,
                     uint32_t len, struct timpani_evt_id* id_out);

/*
 * Worker: wait for the next Event of this thread's source and start its Job
 * (exactly one Event). 0: *ev filled, Job open.
 * TIMPANI_EVT_E_INACTIVE: cannot wait now (a short back-off runs inside the
 * call); call timpani_evt_init() and retry.
 * TIMPANI_EVT_E_STATE: the previous Job was not ended with done(), or the
 * same Task is already bound to the Phase 0 009 Data protocol.
 * TIMPANI_EVT_E_INVAL: @ev is NULL.
 */
int timpani_evt_wait(struct timpani_evt_event* ev);

/*
 * Worker: end the open Job. Mandatory for every Job; the next wait does not
 * complete it implicitly. 0: recorded (a Job that ends after its deadline
 * is recorded as a deadline miss). TIMPANI_EVT_E_STATE: no open Job.
 * TIMPANI_EVT_E_INVAL: @outcome is neither COMPLETED nor DISCARDED; the Job
 * is ended as DISCARDED. TIMPANI_EVT_E_INACTIVE: the Job had already been
 * closed by TIMPANI (ABANDONED). done always closes the open Job.
 */
int timpani_evt_done(int outcome);

#ifdef __cplusplus
}
#endif
