/*
 * SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
 * SPDX-License-Identifier: MIT
 */

#include <libttsched.h>
#include <sys/prctl.h>
#include <timpani_rt.h>

#include <chrono>
#include <iostream>
#include <thread>

/* Sleep while timpani-n has not published the TT slot yet. */
constexpr std::chrono::milliseconds TT_FALLBACK_PERIOD{20};

extern "C" {

int timpani_rt_init(void)
{
    std::cout << "[libtimpani_rt] timpani_rt_init: Library initialized "
                 "successfully."
              << std::endl;
    return 0;
}

int timpani_tt_register(const char* workload_id, const char* task_id)
{
    // timpani-n finds the TT task by its thread name (at most 15 chars).
    prctl(PR_SET_NAME, task_id, 0, 0, 0);

    std::cout << "[libtimpani_rt] timpani_tt_register: Registering L1 TT -> "
                 "workload: \""
              << workload_id << "\", task (thread name): \"" << task_id << "\""
              << std::endl;

    ttsched_init();
    return 0;
}

int timpani_tt_wait_period(void)
{
    if (ttsched_wait_next_period() != 0) {
        std::this_thread::sleep_for(TT_FALLBACK_PERIOD);
    }
    return 0;
}
}
