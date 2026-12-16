/*
 * SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
 * SPDX-License-Identifier: MIT
 */

/**
 * @file timpani_rt.h
 * @brief Thin L1 (TT) wrapper of the SOME/IP example over libttsched.
 *
 * Event-driven (L2) work uses libtimpani_evt (sample-apps/src/timpani_evt.h)
 * instead; this library has no shared memory and no fault checks of its own
 * (feature 008, SRS-008 FR-L-006).
 */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Library start-up, once per process. Prints one ready line.
 * @return 0
 */
int timpani_rt_init(void);

/**
 * @brief Names the calling thread @p task_id and maps the TT slot of that
 *        name (timpani-n finds the TT task by its thread name).
 * @param workload_id workload id, for the log line only
 * @param task_id task id = thread name, at most 15 characters
 * @return 0
 */
int timpani_tt_register(const char* workload_id, const char* task_id);

/**
 * @brief Blocks until the next TT period starts. Falls back to a 20 ms
 *        sleep while timpani-n has not published the slot yet.
 * @return 0
 */
int timpani_tt_wait_period(void);

#ifdef __cplusplus
}
#endif
