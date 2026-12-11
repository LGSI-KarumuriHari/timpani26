// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifndef TIMPANI_DATA_NAME
#define TIMPANI_DATA_NAME "/timpani_data"
#endif
#define TIMPANI_DATA_MAGIC 0x44415441U /* "DATA" */
#define TIMPANI_DATA_ABI_VERSION 1U
#define TIMPANI_DATA_MAX_TASKS 32U
#define TIMPANI_DATA_MAX_OUT_EDGES 8U

#define TIMPANI_DATA_PUB_WRITER_PENDING 0x80000000U
#define TIMPANI_DATA_PUB_ACTIVE_MASK 0x7FFFFFFFU
#define TIMPANI_DATA_TRIG_ALL 0U
#define TIMPANI_DATA_TRIG_ANY 1U

#define TIMPANI_DATA_READY_MASK 0x0000FFFFULL
#define TIMPANI_DATA_SOURCE_STATE_MASK 0x00030000ULL
#define TIMPANI_DATA_SOURCE_STATE_FREE 0x00000000ULL
#define TIMPANI_DATA_SOURCE_STATE_PUBLISHED 0x00010000ULL
#define TIMPANI_DATA_SOURCE_STATE_CLAIMED 0x00020000ULL
#define TIMPANI_DATA_SLOT_ACTIVATED 0x00040000ULL
#define TIMPANI_DATA_SOURCE_HAS_TOKEN TIMPANI_DATA_SLOT_ACTIVATED
#define TIMPANI_DATA_READY_SEQUENCE_SHIFT 32
#define TIMPANI_DATA_READY_SEQUENCE_MASK 0xFFFFFFFFULL

enum timpani_data_exec_model {
    TIMPANI_DATA_EXEC_TT = 0,
    TIMPANI_DATA_EXEC_CBS = 1,
};

struct timpani_data_out_edge {
    uint16_t dst_slot_idx;
    uint16_t bit_idx;
};

struct timpani_data_header {
    uint32_t magic;
    uint16_t abi_version;
    uint16_t reserved0;
    uint32_t abi_size;
    uint32_t publication_guard;
    uint64_t instance_id;
    uint64_t publication_generation;
    uint64_t schedule_generation;
    uint64_t origin_epoch_ns;
    uint64_t hyperperiod_us;
    uint32_t n_pipeline_tasks;
    uint32_t max_pipeline_tasks;
};

struct timpani_data_slot {
    uint64_t workload_id_hash;
    uint64_t task_id_hash;
    uint64_t ready_state;
    uint32_t required_mask;
    uint32_t dispatch_counter;
    uint16_t num_out_edges;
    uint16_t trigger_mode;
    uint16_t execution_model;
    uint16_t reserved;
    struct timpani_data_out_edge out_edges[TIMPANI_DATA_MAX_OUT_EDGES];
};

struct timpani_data_shm {
    struct timpani_data_header header;
    struct timpani_data_slot pipeline[TIMPANI_DATA_MAX_TASKS];
};

#ifdef __cplusplus
#define TIMPANI_DATA_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define TIMPANI_DATA_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

TIMPANI_DATA_STATIC_ASSERT(__atomic_always_lock_free(sizeof(uint64_t), 0),
                           "ready_state must be lock-free");
TIMPANI_DATA_STATIC_ASSERT(sizeof(struct timpani_data_slot) == 72,
                           "Pipeline slot ABI size");
TIMPANI_DATA_STATIC_ASSERT(sizeof(struct timpani_data_shm) ==
                               sizeof(struct timpani_data_header) +
                                   TIMPANI_DATA_MAX_TASKS *
                                       sizeof(struct timpani_data_slot),
                           "Data SHM ABI size");
