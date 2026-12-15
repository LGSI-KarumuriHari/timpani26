// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "libttsched.h"
#include "timpani_data_shm.h"
#include "timpani_data_shm_proto.h"
#include "timpani_evt.h"
#include "timpani_evt_shm_proto.h"
#include "ttsched_shm.h"

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                    #condition);                                               \
            exit(1);                                                           \
        }                                                                      \
    } while (0)

struct consumer_context {
    const char* name;
    uint32_t expected_token;
    int wait_only;
    atomic_int initialized;
    int result;
    int error_number;
};

struct tt_context {
    atomic_int initialized;
    atomic_int snapshot_ready;
    atomic_int continue_wait;
    atomic_int error_seen;
    int result;
    int error_number;
};

struct signal_context {
    atomic_int initialized;
    atomic_int start;
    atomic_int winner_paused;
    atomic_int allow_winner;
    int use_hook;
    int result;
};

#ifdef TIMPANI_TEST_HOOKS
void ttsched_test_set_wait_snapshot_hook(void (*hook)(void*), void* context);
void ttsched_test_set_source_after_cas_hook(void (*hook)(void*), void* context);
void ttsched_test_set_fanout_before_publish_hook(void (*hook)(void*),
                                                 void* context);
void ttsched_test_set_fanout_before_mutation_hook(void (*hook)(void*),
                                                  void* context);
#endif

static struct timpani_ttsched_shm* g_tt_shm;
static struct timpani_data_shm* g_data_shm;
static int g_tt_fd = -1;
static int g_data_fd = -1;
static struct timpani_evt_shm* g_evt_shm;
static int g_evt_fd = -1;
static atomic_int g_adapter_publish;

static uint64_t monotonic_ns_test(void);

static int wait_for_atomic(atomic_int* flag)
{
    const uint64_t deadline = monotonic_ns_test() + 2000000000ULL;

    while (!atomic_load(flag)) {
        if (monotonic_ns_test() >= deadline) return -1;
        usleep(100);
    }
    return 0;
}

static int join_thread_bounded(pthread_t thread)
{
    struct timespec deadline;

    CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 2;
    return pthread_timedjoin_np(thread, NULL, &deadline);
}

static uint64_t monotonic_ns_test(void)
{
    struct timespec now;

    CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static void create_objects(void)
{
    uint32_t publishing;

    shm_unlink(TIMPANI_TTSCHED_SHM_NAME);
    shm_unlink(TIMPANI_DATA_NAME);
    shm_unlink(TIMPANI_EVT_SHM_PATH);
    g_tt_fd =
        shm_open(TIMPANI_TTSCHED_SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0660);
    CHECK(g_tt_fd >= 0);
    CHECK(ftruncate(g_tt_fd, sizeof(struct timpani_ttsched_shm)) == 0);
    g_tt_shm = mmap(NULL, sizeof(*g_tt_shm), PROT_READ | PROT_WRITE, MAP_SHARED,
                    g_tt_fd, 0);
    CHECK(g_tt_shm != MAP_FAILED);
    memset(g_tt_shm, 0, sizeof(*g_tt_shm));
    publishing = ttsched_shm_begin_publish(g_tt_shm);
    ttsched_shm_store_name(g_tt_shm, 0, "source");
    ttsched_shm_store_name(g_tt_shm, 1, "fusion");
    ttsched_shm_store_name(g_tt_shm, 2, "sink");
    ttsched_shm_store_name(g_tt_shm, 3, "ordinary");
    ttsched_shm_store_n_tasks(g_tt_shm, 4);
    CHECK(ttsched_shm_end_publish(g_tt_shm, publishing) == 2U);

    g_data_fd = shm_open(TIMPANI_DATA_NAME, O_CREAT | O_EXCL | O_RDWR, 0660);
    CHECK(g_data_fd >= 0);
    CHECK(ftruncate(g_data_fd, sizeof(struct timpani_data_shm)) == 0);
    g_data_shm = mmap(NULL, sizeof(*g_data_shm), PROT_READ | PROT_WRITE,
                      MAP_SHARED, g_data_fd, 0);
    CHECK(g_data_shm != MAP_FAILED);
    memset(g_data_shm, 0, sizeof(*g_data_shm));
    g_data_shm->header.abi_version = TIMPANI_DATA_ABI_VERSION;
    g_data_shm->header.abi_size = sizeof(*g_data_shm);
    g_data_shm->header.instance_id = 1;
    g_data_shm->header.schedule_generation = 2;
    g_data_shm->header.publication_generation = 2;
    g_data_shm->header.n_pipeline_tasks = 3;
    g_data_shm->header.max_pipeline_tasks = TIMPANI_DATA_MAX_TASKS;

    g_data_shm->pipeline[0].execution_model = TIMPANI_DATA_EXEC_CBS;
    g_data_shm->pipeline[0].num_out_edges = 1;
    g_data_shm->pipeline[0].out_edges[0].dst_slot_idx = 1;
    g_data_shm->pipeline[0].out_edges[0].bit_idx = 0;
    g_data_shm->pipeline[1].required_mask = 1U;
    g_data_shm->pipeline[1].execution_model = TIMPANI_DATA_EXEC_CBS;
    g_data_shm->pipeline[1].num_out_edges = 1;
    g_data_shm->pipeline[1].out_edges[0].dst_slot_idx = 2;
    g_data_shm->pipeline[1].out_edges[0].bit_idx = 0;
    g_data_shm->pipeline[2].required_mask = 1U;
    g_data_shm->pipeline[2].execution_model = TIMPANI_DATA_EXEC_TT;

    __atomic_store_n(&g_data_shm->header.magic, TIMPANI_DATA_MAGIC,
                     __ATOMIC_RELEASE);
}

static void destroy_objects(void)
{
    if (g_evt_shm && g_evt_shm != MAP_FAILED)
        munmap(g_evt_shm, sizeof(*g_evt_shm));
    if (g_evt_fd >= 0) close(g_evt_fd);
    shm_unlink(TIMPANI_EVT_SHM_PATH);
    if (g_data_shm && g_data_shm != MAP_FAILED)
        munmap(g_data_shm, sizeof(*g_data_shm));
    if (g_tt_shm && g_tt_shm != MAP_FAILED) munmap(g_tt_shm, sizeof(*g_tt_shm));
    if (g_data_fd >= 0) close(g_data_fd);
    if (g_tt_fd >= 0) close(g_tt_fd);
    shm_unlink(TIMPANI_DATA_NAME);
    shm_unlink(TIMPANI_TTSCHED_SHM_NAME);
}

static void* consumer_thread(void* argument)
{
    struct consumer_context* ctx = argument;
    uint32_t token;

    CHECK(prctl(PR_SET_NAME, ctx->name, 0, 0, 0) == 0);
    ttsched_init();
    atomic_store(&ctx->initialized, 1);
    ctx->result = ttsched_wait_data(&token);
    ctx->error_number = errno;
    if (ctx->result == 0) {
        CHECK(token == ctx->expected_token);
        if (!ctx->wait_only) {
            ctx->result = ttsched_signal_ready(token);
            ctx->error_number = errno;
        }
    }
    return NULL;
}

static void* authorized_adapter_thread(void* argument)
{
    struct consumer_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "adapter", 0, 0, 0) == 0);
    ttsched_init();
    atomic_store(&ctx->initialized, 1);
    while (!atomic_load(&g_adapter_publish)) usleep(100);
    ctx->result = ttsched_release_source("source", 1);
    CHECK(ctx->result == 0);
    CHECK(ttsched_release_source("fusion", 1) == -1);
    CHECK(errno == EINVAL);
    CHECK(ttsched_release_source("source_1234567890", 2) == -1);
    CHECK(errno == EINVAL);
    ctx->error_number = errno;
    return NULL;
}

static void invalidate_pair_after_source_cas(void* context);

static void pause_fanout_winner(void* context)
{
    struct signal_context* ctx = context;

    atomic_store(&ctx->winner_paused, 1);
    CHECK(wait_for_atomic(&ctx->allow_winner) == 0);
}

static void* signal_source_thread(void* argument)
{
    struct signal_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    ttsched_init();
    atomic_store(&ctx->initialized, 1);
#ifdef TIMPANI_TEST_HOOKS
    if (ctx->use_hook == 1)
        ttsched_test_set_fanout_before_publish_hook(pause_fanout_winner, ctx);
    else if (ctx->use_hook == 2)
        ttsched_test_set_fanout_before_mutation_hook(pause_fanout_winner, ctx);
#endif
    CHECK(wait_for_atomic(&ctx->start) == 0);
    ctx->result = ttsched_signal_ready(0);
    return NULL;
}

static void* provisional_adapter_thread(void* argument)
{
    struct consumer_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "provisional_adapter", 0, 0, 0) == 0);
    ttsched_init();
    ctx->result = ttsched_release_source("source", 1);
    ctx->error_number = errno;
    CHECK(ctx->result == -1 && ctx->error_number == ESTALE);
    g_data_shm->pipeline[0].ready_state =
        timpani_data_source_word(0, TIMPANI_DATA_SOURCE_STATE_FREE);
    ctx->result = ttsched_release_source("source", 1);
    ctx->error_number = errno;
    return NULL;
}

static void* post_cas_adapter_thread(void* argument)
{
    struct consumer_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "post_cas_adapter", 0, 0, 0) == 0);
    ttsched_init();
#ifdef TIMPANI_TEST_HOOKS
    ttsched_test_set_source_after_cas_hook(invalidate_pair_after_source_cas,
                                           NULL);
#endif
    ctx->result = ttsched_release_source("source", 0);
    ctx->error_number = errno;
#ifdef TIMPANI_TEST_HOOKS
    ttsched_test_set_source_after_cas_hook(NULL, NULL);
#endif
    __atomic_store_n(&g_data_shm->header.schedule_generation,
                     __atomic_load_n(&g_tt_shm->generation, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    return NULL;
}

static void* read_only_adapter_thread(void* argument)
{
    struct consumer_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "read_adapter", 0, 0, 0) == 0);
    ttsched_init();
    ctx->result = ttsched_release_source("source", 0);
    ctx->error_number = errno;
    return NULL;
}

static void* late_adapter_thread(void* argument)
{
    struct consumer_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "late_adapter", 0, 0, 0) == 0);
    ttsched_init();
    ctx->result = ttsched_release_source("source", 2);
    ctx->error_number = errno;
    return NULL;
}

static void ordinary_wait_snapshot_hook(void* context)
{
    struct tt_context* ctx = context;

    atomic_store(&ctx->snapshot_ready, 1);
}

static void* retrying_tt_thread(void* argument)
{
    struct tt_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "ordinary", 0, 0, 0) == 0);
    ttsched_init();
#ifdef TIMPANI_TEST_HOOKS
    ttsched_test_set_wait_snapshot_hook(ordinary_wait_snapshot_hook, ctx);
#endif
    atomic_store(&ctx->initialized, 1);
    ctx->result = ttsched_wait_next_period();
    ctx->error_number = errno;
    atomic_store(&ctx->error_seen, 1);
    if (ctx->result != 0 && ctx->error_number == EAGAIN) {
        CHECK(wait_for_atomic(&ctx->continue_wait) == 0);
        ctx->result = ttsched_wait_next_period();
        ctx->error_number = errno;
    }
    return NULL;
}

static void* ordinary_tt_thread(void* argument)
{
    struct tt_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "ordinary", 0, 0, 0) == 0);
    ttsched_init();
#ifdef TIMPANI_TEST_HOOKS
    ttsched_test_set_wait_snapshot_hook(ordinary_wait_snapshot_hook, ctx);
#endif
    atomic_store(&ctx->initialized, 1);
    ctx->result = ttsched_wait_next_period();
    ctx->error_number = errno;
    return NULL;
}

static void test_layout(void)
{
    CHECK(sizeof(struct timpani_data_shm) ==
          sizeof(struct timpani_data_header) +
              TIMPANI_DATA_MAX_TASKS * sizeof(struct timpani_data_slot));
    CHECK(__atomic_always_lock_free(sizeof(uint64_t), 0));
    CHECK(sizeof(struct timpani_data_slot) == 72);
}

static void test_source_and_successor(void)
{
    struct consumer_context fusion = {
        .name = "fusion", .expected_token = 0, .wait_only = 0, .result = -999};
    struct consumer_context sink = {
        .name = "sink", .expected_token = 0, .wait_only = 0, .result = -999};
    pthread_t fusion_thread;
    pthread_t sink_thread;
    uint32_t token = UINT32_MAX;

    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    ttsched_init();
    CHECK(pthread_create(&fusion_thread, NULL, consumer_thread, &fusion) == 0);
    CHECK(pthread_create(&sink_thread, NULL, consumer_thread, &sink) == 0);
    CHECK(wait_for_atomic(&fusion.initialized) == 0);
    CHECK(wait_for_atomic(&sink.initialized) == 0);
    CHECK(ttsched_release_source("source", 0) == 0);
    CHECK(ttsched_current_job_token(&token) == 0 && token == 0);
    CHECK(ttsched_signal_ready(token) == 0);
    CHECK(timpani_data_ld32(&g_data_shm->pipeline[1].dispatch_counter) == 1U);

    CHECK(ttsched_release_source("source", 0) == -1);
    CHECK(errno == EALREADY || errno == ESTALE);

    CHECK(pthread_join(fusion_thread, NULL) == 0);
    CHECK(fusion.result == 0);
    CHECK(timpani_data_ready_sequence(
              timpani_data_ld64(&g_data_shm->pipeline[2].ready_state)) == 1U);

    CHECK(ttsched_shm_publish_release(g_tt_shm, 2, 123456789ULL) == 1U);
    __atomic_store_n(&g_data_shm->pipeline[2].dispatch_counter, 1U,
                     __ATOMIC_RELEASE);
    CHECK(syscall(SYS_futex,
                  (uint32_t*)&g_data_shm->pipeline[2].dispatch_counter,
                  FUTEX_WAKE, 1, NULL, NULL, 0) >= 0);
    CHECK(pthread_join(sink_thread, NULL) == 0);
    if (sink.result != 0)
        fprintf(stderr, "sink result=%d errno=%d\n", sink.result,
                sink.error_number);
    CHECK(sink.result == 0);
}

static void test_stale_pair(void)
{
    uint32_t token;

    __atomic_store_n(&g_data_shm->header.schedule_generation, 4ULL,
                     __ATOMIC_RELEASE);
    CHECK(prctl(PR_SET_NAME, "fusion", 0, 0, 0) == 0);
    ttsched_init();
    CHECK(ttsched_wait_data(&token) == -1);
    CHECK(errno == ESTALE);
    __atomic_store_n(&g_data_shm->header.schedule_generation, 2ULL,
                     __ATOMIC_RELEASE);
}

static void test_ordinary_tt_ignores_data(void)
{
    struct tt_context ctx = {.result = -999};
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, ordinary_tt_thread, &ctx) == 0);
    CHECK(wait_for_atomic(&ctx.snapshot_ready) == 0);
    CHECK(ttsched_shm_publish_release(g_tt_shm, 3, 333333333ULL) == 1U);
    CHECK(syscall(SYS_futex, (uint32_t*)&g_tt_shm->tasks[3].counter, FUTEX_WAKE,
                  1, NULL, NULL, 0) >= 0);
    CHECK(join_thread_bounded(thread) == 0);
    CHECK(ctx.result == 0);
}

static void test_pending_tt_source(void)
{
    uint32_t token;

    g_data_shm->pipeline[0].execution_model = TIMPANI_DATA_EXEC_TT;
    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    g_data_shm->pipeline[1].ready_state = 0;
    g_data_shm->pipeline[1].dispatch_counter = 0;
    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    ttsched_init();
    g_data_shm->pipeline[0].ready_state =
        timpani_data_source_word(0, TIMPANI_DATA_SOURCE_STATE_PUBLISHED);
    g_tt_shm->releases[0].version = 2U;
    g_tt_shm->releases[0].counter = 1U;
    g_tt_shm->releases[0].deadline_ns = 222222222ULL;
    CHECK(ttsched_wait_next_period_until(monotonic_ns_test() + 10000000ULL) ==
          -1);
    if (errno != EAGAIN) fprintf(stderr, "pending release errno=%d\n", errno);
    CHECK(errno == EAGAIN);
    CHECK(ttsched_shm_publish_release(g_tt_shm, 0, 222222222ULL) == 1U);
    CHECK(ttsched_wait_next_period() == 0);
    CHECK(ttsched_current_job_token(&token) == 0);
    CHECK(token == 0U);
    CHECK(ttsched_signal_ready(token) == 0);
}

static void test_invalid_arguments_and_mask(void)
{
    uint32_t token = 1;
    uint64_t before;

    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    g_data_shm->pipeline[0].execution_model = TIMPANI_DATA_EXEC_CBS;
    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    ttsched_init();
    CHECK(ttsched_release_source(NULL, 0) == -1);
    CHECK(errno == EINVAL);
    before = timpani_data_ld64(&g_data_shm->pipeline[1].ready_state);
    g_data_shm->pipeline[1].required_mask |= 0x10000U;
    if (ttsched_release_source("source", 0) != 0) {
        fprintf(stderr, "release mask test failed: errno=%d\n", errno);
        exit(1);
    }
    CHECK(ttsched_current_job_token(&token) == 0);
    CHECK(ttsched_signal_ready(token) == -1);
    CHECK(errno == EINVAL);
    CHECK(timpani_data_ld64(&g_data_shm->pipeline[1].ready_state) == before);
    g_data_shm->pipeline[1].required_mask &= ~0x10000U;
}

/* Issue #76 isolation: a latched ordinary TT task keeps running on 011
 * even when the independent 009 object is retired underneath it. */
static void test_ordinary_survives_retired_overlay(void)
{
    struct tt_context ctx = {.result = -999};
    pthread_t thread;
    uint32_t saved_magic;

    saved_magic = timpani_data_ld32(&g_data_shm->header.magic);
    CHECK(pthread_create(&thread, NULL, ordinary_tt_thread, &ctx) == 0);
    CHECK(wait_for_atomic(&ctx.snapshot_ready) == 0);
    __atomic_store_n(&g_data_shm->header.magic, 0U, __ATOMIC_RELEASE);
    CHECK(ttsched_shm_publish_release(g_tt_shm, 3, 999999999ULL) == 2U);
    CHECK(syscall(SYS_futex, (uint32_t*)&g_tt_shm->tasks[3].counter, FUTEX_WAKE,
                  1, NULL, NULL, 0) >= 0);
    CHECK(join_thread_bounded(thread) == 0);
    if (ctx.result != 0)
        fprintf(stderr, "ordinary retired-overlay result=%d errno=%d\n",
                ctx.result, ctx.error_number);
    CHECK(ctx.result == 0);
    __atomic_store_n(&g_data_shm->header.magic, saved_magic, __ATOMIC_RELEASE);
}

static void test_initial_publication_is_retryable(void)
{
    uint16_t model;

    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    __atomic_store_n(&g_data_shm->header.magic, 0U, __ATOMIC_RELEASE);
    ttsched_init();
    CHECK(ttsched_data_metadata(&model, NULL) == -1);
    CHECK(errno == EAGAIN);
    __atomic_store_n(&g_data_shm->header.magic, TIMPANI_DATA_MAGIC,
                     __ATOMIC_RELEASE);
    CHECK(ttsched_data_metadata(&model, NULL) == 0);
    __atomic_store_n(&g_data_shm->header.magic, 0U, __ATOMIC_RELEASE);
    CHECK(ttsched_data_metadata(&model, NULL) == -1);
    CHECK(errno == ESTALE);
    __atomic_store_n(&g_data_shm->header.magic, TIMPANI_DATA_MAGIC,
                     __ATOMIC_RELEASE);
}

static void test_tt_wait_retries_behind_release(void)
{
    struct consumer_context sink = {
        .name = "sink", .expected_token = 0, .wait_only = 1, .result = -999};
    pthread_t thread;

    g_tt_shm->releases[2].version = 2U;
    g_tt_shm->releases[2].counter = 0U;
    g_tt_shm->tasks[2].counter = 0U;
    g_data_shm->pipeline[2].dispatch_counter = 0U;
    g_data_shm->pipeline[2].ready_state = 0ULL;
    CHECK(pthread_create(&thread, NULL, consumer_thread, &sink) == 0);
    while (!atomic_load(&sink.initialized)) usleep(100);
    __atomic_store_n(&g_data_shm->pipeline[2].dispatch_counter, 1U,
                     __ATOMIC_RELEASE);
    CHECK(syscall(SYS_futex,
                  (uint32_t*)&g_data_shm->pipeline[2].dispatch_counter,
                  FUTEX_WAKE, 1, NULL, NULL, 0) >= 0);
    usleep(20000);
    CHECK(ttsched_shm_publish_release(g_tt_shm, 2, 777777777ULL) == 1U);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(sink.result == 0);
}

static void test_wait_rechecks_pair(void)
{
    struct consumer_context sink = {
        .name = "sink", .expected_token = 0, .wait_only = 1, .result = -999};
    pthread_t thread;

    __atomic_store_n(&g_data_shm->pipeline[2].ready_state, 0ULL,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&g_data_shm->pipeline[2].dispatch_counter, 0U,
                     __ATOMIC_RELEASE);
    CHECK(pthread_create(&thread, NULL, consumer_thread, &sink) == 0);
    while (!atomic_load(&sink.initialized)) usleep(100);
    usleep(10000);
    __atomic_store_n(&g_data_shm->header.schedule_generation, 4ULL,
                     __ATOMIC_RELEASE);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(sink.result == -1);
    if (sink.error_number != ESTALE)
        fprintf(stderr, "wait recheck errno=%d\n", sink.error_number);
    CHECK(sink.error_number == ESTALE);
    __atomic_store_n(&g_data_shm->header.schedule_generation, 2ULL,
                     __ATOMIC_RELEASE);
}

static void test_invalid_pipeline_pair_fails_closed(void)
{
    uint16_t model;
    uint64_t saved = timpani_data_ld64(&g_data_shm->header.schedule_generation);

    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    g_data_shm->pipeline[0].execution_model = TIMPANI_DATA_EXEC_TT;
    g_data_shm->pipeline[0].required_mask = 0U;
    g_data_shm->pipeline[0].num_out_edges = 1U;
    ttsched_init();
    __atomic_store_n(&g_data_shm->header.schedule_generation, 4ULL,
                     __ATOMIC_RELEASE);
    CHECK(ttsched_data_metadata(&model, NULL) == -1);
    CHECK(errno == ESTALE);
    __atomic_store_n(&g_data_shm->header.schedule_generation, saved,
                     __ATOMIC_RELEASE);
}

static void test_same_generation_role_publication(void)
{
    struct tt_context ctx = {.result = -999};
    pthread_t thread;

    __atomic_store_n(&g_data_shm->header.magic, 0U, __ATOMIC_RELEASE);
    CHECK(pthread_create(&thread, NULL, retrying_tt_thread, &ctx) == 0);
    CHECK(wait_for_atomic(&ctx.snapshot_ready) == 0);
    g_data_shm->header.n_pipeline_tasks = 4;
    g_data_shm->header.schedule_generation = 2;
    g_data_shm->header.publication_generation = 2;
    g_data_shm->pipeline[3].execution_model = TIMPANI_DATA_EXEC_TT;
    g_data_shm->pipeline[3].num_out_edges = 1;
    g_data_shm->pipeline[3].required_mask = 0;
    g_data_shm->pipeline[3].out_edges[0].dst_slot_idx = 1;
    g_data_shm->pipeline[3].out_edges[0].bit_idx = 0;
    g_data_shm->pipeline[3].ready_state =
        timpani_data_source_word(2, TIMPANI_DATA_SOURCE_STATE_PUBLISHED);
    __atomic_store_n(&g_data_shm->header.magic, TIMPANI_DATA_MAGIC,
                     __ATOMIC_RELEASE);
    CHECK(ttsched_shm_publish_release(g_tt_shm, 3, 555555555ULL) == 3U);
    CHECK(syscall(SYS_futex, (uint32_t*)&g_tt_shm->tasks[3].counter, FUTEX_WAKE,
                  1, NULL, NULL, 0) >= 0);
    CHECK(wait_for_atomic(&ctx.error_seen) == 0);
    atomic_store(&ctx.continue_wait, 1);
    CHECK(join_thread_bounded(thread) == 0);
    if (ctx.result != 0)
        fprintf(stderr, "role publication result errno=%d\n", ctx.error_number);
    CHECK(ctx.result == 0);
    g_data_shm->header.n_pipeline_tasks = 3;
    g_data_shm->pipeline[3].ready_state = 0;
}

static void test_missing_opposite_probe_retry(void)
{
    struct timpani_evt_event event;
    uint16_t model;

    shm_unlink(TIMPANI_EVT_SHM_PATH);
    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    ttsched_init();
    CHECK(ttsched_data_metadata(&model, NULL) == 0);

    g_evt_fd = shm_open(TIMPANI_EVT_SHM_PATH, O_CREAT | O_EXCL | O_RDWR, 0660);
    CHECK(g_evt_fd >= 0);
    CHECK(ftruncate(g_evt_fd, sizeof(struct timpani_evt_shm)) == 0);
    g_evt_shm = mmap(NULL, sizeof(*g_evt_shm), PROT_READ | PROT_WRITE,
                     MAP_SHARED, g_evt_fd, 0);
    CHECK(g_evt_shm != MAP_FAILED);
    CHECK(timpani_evt_shm_format(g_evt_shm, 1) == 0);
    CHECK(timpani_evt_shm_pin(g_evt_shm, 1, "source") == 0);
    CHECK(timpani_evt_shm_activate(g_evt_shm, 1, 1000, 0, 1, 1) == 0);
    ttsched_init();
    CHECK(ttsched_data_metadata(&model, NULL) == -1);
    CHECK(errno == EEXIST);
    timpani_evt_init();
    CHECK(timpani_evt_wait(&event) == TIMPANI_EVT_E_STATE);
    munmap(g_evt_shm, sizeof(*g_evt_shm));
    g_evt_shm = NULL;
    close(g_evt_fd);
    g_evt_fd = -1;
    shm_unlink(TIMPANI_EVT_SHM_PATH);
}

static void test_missing_data_probe_retry(void)
{
    struct timpani_evt_event event;
    struct timpani_data_shm* replacement;
    int replacement_fd;

    CHECK(shm_unlink(TIMPANI_DATA_NAME) == 0);
    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    timpani_evt_init();

    replacement_fd =
        shm_open(TIMPANI_DATA_NAME, O_CREAT | O_EXCL | O_RDWR, 0660);
    CHECK(replacement_fd >= 0);
    CHECK(ftruncate(replacement_fd, sizeof(struct timpani_data_shm)) == 0);
    replacement = mmap(NULL, sizeof(*replacement), PROT_READ | PROT_WRITE,
                       MAP_SHARED, replacement_fd, 0);
    CHECK(replacement != MAP_FAILED);
    memcpy(replacement, g_data_shm, sizeof(*replacement));
    timpani_evt_refresh_protocol_probe();
    CHECK(timpani_evt_wait(&event) == TIMPANI_EVT_E_STATE);

    munmap(replacement, sizeof(*replacement));
    close(replacement_fd);
    shm_unlink(TIMPANI_DATA_NAME);
}

/* Replace the Event object under a distinct instance id so the library
 * re-attaches instead of keeping an equal-instance retired mapping. */
static void reset_evt_object(uint32_t instance)
{
    if (g_evt_shm && g_evt_shm != MAP_FAILED)
        munmap(g_evt_shm, sizeof(*g_evt_shm));
    if (g_evt_fd >= 0) close(g_evt_fd);
    CHECK(shm_unlink(TIMPANI_EVT_SHM_PATH) == 0 || errno == ENOENT);
    g_evt_fd =
        shm_open(TIMPANI_EVT_SHM_PATH, O_CREAT | O_EXCL | O_RDWR, 0660);
    CHECK(g_evt_fd >= 0);
    CHECK(ftruncate(g_evt_fd, sizeof(struct timpani_evt_shm)) == 0);
    g_evt_shm = mmap(NULL, sizeof(*g_evt_shm), PROT_READ | PROT_WRITE,
                     MAP_SHARED, g_evt_fd, 0);
    CHECK(g_evt_shm != MAP_FAILED);
    CHECK(timpani_evt_shm_format(g_evt_shm, instance) == 0);
}

static atomic_int g_idle_started;
static atomic_int g_idle_finished;
static int g_idle_wait_rc;
static int g_idle_done_rc;

static void* idle_wait_thread(void* argument)
{
    struct timpani_evt_event event;

    (void)argument;
    CHECK(prctl(PR_SET_NAME, "idletask", 0, 0, 0) == 0);
    timpani_evt_init();
    atomic_store(&g_idle_started, 1);
    g_idle_wait_rc = timpani_evt_wait(&event);
    if (g_idle_wait_rc == 0)
        g_idle_done_rc = timpani_evt_done(TIMPANI_EVT_COMPLETED);
    atomic_store(&g_idle_finished, 1);
    return NULL;
}

/* An idle wait is not source inactivity: passing the recheck timeout
 * while the source stays active must keep blocking, not return
 * E_INACTIVE into the caller's back-off and re-attach path. */
static void test_idle_wait_is_not_inactive(void)
{
    pthread_t thread;
    timpani_evt_t handle;
    struct timpani_evt_id id;
    uint64_t payload = 0x5eed;

    reset_evt_object(11);
    CHECK(timpani_evt_shm_pin(g_evt_shm, 2, "idletask") == 0);
    CHECK(timpani_evt_shm_activate(g_evt_shm, 2, 1000, 0, 1, 1) == 0);
    CHECK(pthread_create(&thread, NULL, idle_wait_thread, NULL) == 0);
    CHECK(wait_for_atomic(&g_idle_started) == 0);
    /* Longer than two recheck periods (100 ms each): the old behaviour
     * surfaced the timeout as E_INACTIVE and ended the wait. */
    usleep(300000);
    CHECK(atomic_load(&g_idle_finished) == 0);
    handle = timpani_evt_open("idletask");
    CHECK((int)handle >= 0);
    CHECK(timpani_evt_post(handle, 0, &payload, sizeof payload, &id) == 0);
    CHECK(join_thread_bounded(thread) == 0);
    CHECK(g_idle_wait_rc == 0);
    CHECK(g_idle_done_rc == 0);
}

/* The explicit non-RT init is the refresh boundary: after the 009
 * object is replaced underneath the process, the probe must re-attach
 * and see the new pipeline membership instead of the retired mapping. */
static void test_replaced_data_object_rebinds_probe(void)
{
    struct timpani_data_shm* fresh;
    struct timpani_evt_event event;
    struct timpani_evt_id id;
    struct ttsched_snapshot snap;
    timpani_evt_t handle;
    uint64_t payload = 7;
    int fresh_fd;

    CHECK(prctl(PR_SET_NAME, "ordinary", 0, 0, 0) == 0);
    g_data_shm->header.n_pipeline_tasks = 3;
    CHECK(ttsched_shm_read(g_tt_shm, "ordinary", &snap) && snap.valid);
    reset_evt_object(12);
    CHECK(timpani_evt_shm_pin(g_evt_shm, 3, "ordinary") == 0);
    CHECK(timpani_evt_shm_activate(g_evt_shm, 3, 1000, 0, 1, 1) == 0);

    fresh_fd = shm_open(TIMPANI_DATA_NAME, O_CREAT | O_EXCL | O_RDWR, 0660);
    CHECK(fresh_fd >= 0);
    CHECK(ftruncate(fresh_fd, sizeof(struct timpani_data_shm)) == 0);
    fresh = mmap(NULL, sizeof(*fresh), PROT_READ | PROT_WRITE, MAP_SHARED,
                 fresh_fd, 0);
    CHECK(fresh != MAP_FAILED);
    memcpy(fresh, g_data_shm, sizeof(*fresh));
    fresh->header.n_pipeline_tasks = 3; /* outside: no binding */
    CHECK(fresh->header.magic == TIMPANI_DATA_MAGIC);
    CHECK(fresh->header.schedule_generation == snap.generation);

    timpani_evt_init(); /* probe attaches to this object */
    handle = timpani_evt_open("ordinary");
    CHECK((int)handle >= 0);
    CHECK(timpani_evt_post(handle, 0, &payload, sizeof payload, &id) == 0);
    CHECK(timpani_evt_wait(&event) == 0);
    CHECK(timpani_evt_done(TIMPANI_EVT_COMPLETED) == 0);

    /* Daemon restart: the replacement object moves this task into the
     * pipeline. The next explicit init must observe the new binding. */
    CHECK(shm_unlink(TIMPANI_DATA_NAME) == 0);
    munmap(fresh, sizeof(*fresh));
    close(fresh_fd);
    fresh_fd = shm_open(TIMPANI_DATA_NAME, O_CREAT | O_EXCL | O_RDWR, 0660);
    CHECK(fresh_fd >= 0);
    CHECK(ftruncate(fresh_fd, sizeof(struct timpani_data_shm)) == 0);
    fresh = mmap(NULL, sizeof(*fresh), PROT_READ | PROT_WRITE, MAP_SHARED,
                 fresh_fd, 0);
    CHECK(fresh != MAP_FAILED);
    memcpy(fresh, g_data_shm, sizeof(*fresh));
    fresh->header.n_pipeline_tasks = 4; /* inside: Data binding */
    fresh->header.instance_id += 1;
    CHECK(fresh->header.schedule_generation == snap.generation);

    timpani_evt_init();
    CHECK(timpani_evt_post(handle, 0, &payload, sizeof payload, &id) == 0);
    CHECK(timpani_evt_wait(&event) == TIMPANI_EVT_E_STATE);

    munmap(fresh, sizeof(*fresh));
    close(fresh_fd);
    CHECK(shm_unlink(TIMPANI_DATA_NAME) == 0);
}

static void test_protocol_exclusion(void)
{
    struct timpani_evt_event event;
    uint32_t publishing;
    uint16_t model;

    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    ttsched_init();
    CHECK(ttsched_data_metadata(&model, NULL) == 0);

    shm_unlink(TIMPANI_EVT_SHM_PATH);
    g_evt_fd = shm_open(TIMPANI_EVT_SHM_PATH, O_CREAT | O_EXCL | O_RDWR, 0660);
    CHECK(g_evt_fd >= 0);
    CHECK(ftruncate(g_evt_fd, sizeof(struct timpani_evt_shm)) == 0);
    g_evt_shm = mmap(NULL, sizeof(*g_evt_shm), PROT_READ | PROT_WRITE,
                     MAP_SHARED, g_evt_fd, 0);
    CHECK(g_evt_shm != MAP_FAILED);
    ttsched_init();
    CHECK(ttsched_data_metadata(&model, NULL) == 0);
    CHECK(timpani_evt_shm_format(g_evt_shm, 1) == 0);
    CHECK(timpani_evt_shm_pin(g_evt_shm, 0, "eventonly") == 0);
    CHECK(timpani_evt_shm_activate(g_evt_shm, 0, 1000, 0, 1, 1) == 0);

    CHECK(timpani_evt_shm_pin(g_evt_shm, 1, "source") == 0);
    CHECK(timpani_evt_shm_activate(g_evt_shm, 1, 1000, 0, 1, 1) == 0);
    CHECK(ttsched_wait_next_period() == -1);
    CHECK(errno == EEXIST);
    publishing = ttsched_shm_begin_publish(g_tt_shm);
    timpani_evt_init();
    CHECK(ttsched_shm_end_publish(g_tt_shm, publishing) == 4U);
    __atomic_store_n(&g_data_shm->header.schedule_generation, 4ULL,
                     __ATOMIC_RELEASE);
    CHECK(timpani_evt_wait(&event) == TIMPANI_EVT_E_STATE);

    ttsched_init();
    CHECK(ttsched_data_metadata(&model, NULL) == -1);
    CHECK(errno == EEXIST);
    CHECK(ttsched_release_source("source", 0) == -1);
    CHECK(errno == EEXIST);
}

static void test_role_reclassification(void)
{
    struct tt_context ctx = {.result = -999};
    uint32_t publishing;
    pthread_t thread;

    g_data_shm->header.n_pipeline_tasks = 4;
    g_data_shm->header.publication_guard = 0U;
    g_data_shm->header.schedule_generation =
        __atomic_load_n(&g_tt_shm->generation, __ATOMIC_ACQUIRE);
    g_data_shm->header.publication_generation =
        __atomic_load_n(&g_tt_shm->generation, __ATOMIC_ACQUIRE);
    g_data_shm->pipeline[3].execution_model = TIMPANI_DATA_EXEC_TT;
    g_data_shm->pipeline[3].num_out_edges = 1;
    g_data_shm->pipeline[3].required_mask = 0;
    g_data_shm->pipeline[3].out_edges[0].dst_slot_idx = 1;
    g_data_shm->pipeline[3].out_edges[0].bit_idx = 0;
    g_data_shm->pipeline[3].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    CHECK(pthread_create(&thread, NULL, retrying_tt_thread, &ctx) == 0);
    CHECK(wait_for_atomic(&ctx.snapshot_ready) == 0);
    publishing = ttsched_shm_begin_publish(g_tt_shm);
    g_data_shm->header.n_pipeline_tasks = 4;
    g_data_shm->header.publication_guard = TIMPANI_DATA_PUB_WRITER_PENDING;
    g_data_shm->header.schedule_generation = 6;
    g_data_shm->header.publication_generation = 6;
    g_data_shm->pipeline[3].execution_model = TIMPANI_DATA_EXEC_TT;
    g_data_shm->pipeline[3].num_out_edges = 1;
    g_data_shm->pipeline[3].required_mask = 0;
    g_data_shm->pipeline[3].out_edges[0].dst_slot_idx = 1;
    g_data_shm->pipeline[3].out_edges[0].bit_idx = 0;
    g_data_shm->pipeline[3].ready_state =
        timpani_data_source_word(1, TIMPANI_DATA_SOURCE_STATE_FREE);
    CHECK(ttsched_shm_end_publish(g_tt_shm, publishing) == 6U);
    CHECK(ttsched_shm_publish_release(g_tt_shm, 3, 444444444ULL) == 4U);
    CHECK(syscall(SYS_futex, (uint32_t*)&g_tt_shm->tasks[3].counter, FUTEX_WAKE,
                  1, NULL, NULL, 0) >= 0);
    CHECK(wait_for_atomic(&ctx.error_seen) == 0);
    CHECK(ctx.error_number == EAGAIN);

    g_data_shm->header.publication_guard = 0U;
    g_data_shm->pipeline[3].ready_state =
        timpani_data_source_word(3, TIMPANI_DATA_SOURCE_STATE_PUBLISHED);
    atomic_store(&ctx.continue_wait, 1);
    CHECK(join_thread_bounded(thread) == 0);
    CHECK(ctx.result == 0);
}

static void invalidate_pair_after_source_cas(void* context)
{
    (void)context;
    __atomic_store_n(&g_data_shm->header.schedule_generation, 0ULL,
                     __ATOMIC_RELEASE);
}

static void test_release_authorization_commit_and_liveness(void)
{
    struct consumer_context provisional = {.result = -999};
    struct consumer_context post_cas = {.result = -999};
    pthread_t provisional_thread;
    pthread_t post_cas_thread;

    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    CHECK(pthread_create(&provisional_thread, NULL, provisional_adapter_thread,
                         &provisional) == 0);
    CHECK(join_thread_bounded(provisional_thread) == 0);
    CHECK(provisional.result == -1);
    CHECK(provisional.error_number == ENOTSUP);

    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    CHECK(pthread_create(&post_cas_thread, NULL, post_cas_adapter_thread,
                         &post_cas) == 0);
    CHECK(join_thread_bounded(post_cas_thread) == 0);
    CHECK(post_cas.result == -1);
    CHECK(post_cas.error_number == ESTALE);
}

static void test_read_only_lazy_release(void)
{
    struct consumer_context adapter = {.result = -999};
    pthread_t thread;

    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    CHECK(fchmod(g_data_fd, 0440) == 0);
    CHECK(pthread_create(&thread, NULL, read_only_adapter_thread, &adapter) ==
          0);
    CHECK(join_thread_bounded(thread) == 0);
    CHECK(adapter.result == -1);
    CHECK(adapter.error_number == EACCES);
    CHECK(fchmod(g_data_fd, 0660) == 0);
}

static void test_concurrent_fanout_preserves_dispatch(void)
{
    struct signal_context winner = {.result = -999, .use_hook = 1};
    struct signal_context loser = {.result = -999};
    pthread_t winner_thread;
    pthread_t loser_thread;
    uint32_t token;

    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    ttsched_init();
    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    g_data_shm->pipeline[1].ready_state = 0ULL;
    g_data_shm->pipeline[1].dispatch_counter = 0U;
    CHECK(pthread_create(&winner_thread, NULL, signal_source_thread, &winner) ==
          0);
    CHECK(pthread_create(&loser_thread, NULL, signal_source_thread, &loser) ==
          0);
    CHECK(wait_for_atomic(&winner.initialized) == 0);
    CHECK(wait_for_atomic(&loser.initialized) == 0);
    CHECK(ttsched_release_source("source", 0) == 0);
    CHECK(ttsched_current_job_token(&token) == 0);
    CHECK(token == 0U);
    atomic_store(&winner.start, 1);
    CHECK(wait_for_atomic(&winner.winner_paused) == 0);
    atomic_store(&loser.start, 1);
    CHECK(join_thread_bounded(loser_thread) == 0);
    CHECK(loser.result == 0);
    CHECK(timpani_data_ld32(&g_data_shm->pipeline[1].dispatch_counter) == 1U);
    atomic_store(&winner.allow_winner, 1);
    CHECK(join_thread_bounded(winner_thread) == 0);
    CHECK(winner.result == 0);
    CHECK(timpani_data_ld32(&g_data_shm->pipeline[1].dispatch_counter) == 1U);
}

/* A duplicate fan-out that converges on sequence job_token+1 must not
 * complete ALL from, and must not overwrite, the next cycle's ready
 * bits observed mid-mutation. */
static void test_fanout_convergence_next_cycle(void)
{
    struct signal_context staller = {.result = -999, .use_hook = 2};
    const uint64_t next_cycle_ready =
        ((uint64_t)1 << TIMPANI_DATA_READY_SEQUENCE_SHIFT) |
        TIMPANI_DATA_SLOT_ACTIVATED | 1U;
    pthread_t staller_thread;
    uint32_t token;

    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    ttsched_init();
    g_data_shm->pipeline[1].ready_state = 0ULL;
    g_data_shm->pipeline[1].dispatch_counter = 0U;
    CHECK(pthread_create(&staller_thread, NULL, signal_source_thread,
                         &staller) == 0);
    CHECK(wait_for_atomic(&staller.initialized) == 0);
    CHECK(ttsched_release_source("source", 0) == 0);
    CHECK(ttsched_current_job_token(&token) == 0);
    atomic_store(&staller.start, 1);
    CHECK(wait_for_atomic(&staller.winner_paused) == 0);
    /* Another identical call completes token 0 and publishes dispatch. */
    CHECK(ttsched_signal_ready(0) == 0);
    CHECK(timpani_data_ld32(&g_data_shm->pipeline[1].dispatch_counter) == 1U);
    /* The next cycle signals the destination while the stalled caller
     * has observed (and must not use) sequence job_token+1. */
    timpani_data_st64(&g_data_shm->pipeline[1].ready_state,
                      next_cycle_ready);
    atomic_store(&staller.allow_winner, 1);
    CHECK(join_thread_bounded(staller_thread) == 0);
    CHECK(staller.result == 0);
    CHECK(timpani_data_ld64(&g_data_shm->pipeline[1].ready_state) ==
          next_cycle_ready);
    CHECK(timpani_data_ld32(&g_data_shm->pipeline[1].dispatch_counter) == 1U);
}

/* With a quiescent pipeline the duplicate call is the only writer, so
 * its idempotent convergence must leave the destination state and every
 * dispatch counter unchanged (zero-mutation contract). */
static void test_duplicate_signal_zero_mutation(void)
{
    uint64_t ready_before;
    uint32_t token;
    int rc;

    g_data_shm->pipeline[0].ready_state = TIMPANI_DATA_SOURCE_STATE_FREE;
    CHECK(prctl(PR_SET_NAME, "source", 0, 0, 0) == 0);
    ttsched_init();
    g_data_shm->pipeline[1].ready_state = 0ULL;
    g_data_shm->pipeline[1].dispatch_counter = 0U;
    CHECK(ttsched_release_source("source", 0) == 0);
    CHECK(ttsched_current_job_token(&token) == 0);
    CHECK(ttsched_signal_ready(token) == 0);
    CHECK(timpani_data_ld32(&g_data_shm->pipeline[1].dispatch_counter) == 1U);
    ready_before = timpani_data_ld64(&g_data_shm->pipeline[1].ready_state);
    rc = ttsched_signal_ready(token);
    CHECK(rc == 0 || errno == EALREADY || errno == ESTALE);
    CHECK(timpani_data_ld64(&g_data_shm->pipeline[1].ready_state) ==
          ready_before);
    CHECK(timpani_data_ld32(&g_data_shm->pipeline[1].dispatch_counter) == 1U);
    CHECK(timpani_data_source_state(
              timpani_data_ld64(&g_data_shm->pipeline[0].ready_state)) ==
          TIMPANI_DATA_SOURCE_STATE_FREE);
}

static void test_source_authorization(void)
{
    struct consumer_context authorized = {.result = -999};
    struct consumer_context late_adapter = {.result = -999};
    pthread_t authorized_thread;
    pthread_t late_thread;

    g_data_shm->pipeline[0].ready_state =
        timpani_data_source_word(0, TIMPANI_DATA_SOURCE_STATE_FREE);
    __atomic_store_n(&g_data_shm->header.magic, 0U, __ATOMIC_RELEASE);
    atomic_store(&g_adapter_publish, 0);
    CHECK(pthread_create(&authorized_thread, NULL, authorized_adapter_thread,
                         &authorized) == 0);
    CHECK(wait_for_atomic(&authorized.initialized) == 0);
    __atomic_store_n(&g_data_shm->header.magic, TIMPANI_DATA_MAGIC,
                     __ATOMIC_RELEASE);
    atomic_store(&g_adapter_publish, 1);
    CHECK(pthread_join(authorized_thread, NULL) == 0);
    CHECK(authorized.result == 0);
    g_data_shm->pipeline[0].ready_state =
        timpani_data_source_word(1, TIMPANI_DATA_SOURCE_STATE_FREE);
    CHECK(pthread_create(&late_thread, NULL, late_adapter_thread,
                         &late_adapter) == 0);
    CHECK(pthread_join(late_thread, NULL) == 0);
    CHECK(late_adapter.result == -1);
    CHECK(late_adapter.error_number == ENOTSUP);
}

int main(void)
{
    create_objects();
    test_layout();
    test_source_and_successor();
    test_ordinary_tt_ignores_data();
    test_pending_tt_source();
    test_invalid_arguments_and_mask();
    test_release_authorization_commit_and_liveness();
    test_read_only_lazy_release();
    test_concurrent_fanout_preserves_dispatch();
    test_fanout_convergence_next_cycle();
    test_duplicate_signal_zero_mutation();
    test_source_authorization();
    test_stale_pair();
    test_ordinary_survives_retired_overlay();
    test_initial_publication_is_retryable();
    test_tt_wait_retries_behind_release();
    test_wait_rechecks_pair();
    test_same_generation_role_publication();
    test_invalid_pipeline_pair_fails_closed();
    test_missing_opposite_probe_retry();
    test_protocol_exclusion();
    test_role_reclassification();
    test_missing_data_probe_retry();
    test_idle_wait_is_not_inactive();
    test_replaced_data_object_rebinds_probe();
    destroy_objects();
    puts("sample-apps 009 protocol tests passed");
    return 0;
}
