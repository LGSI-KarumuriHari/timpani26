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
    int result;
    int error_number;
};

static struct timpani_ttsched_shm* g_tt_shm;
static struct timpani_data_shm* g_data_shm;
static int g_tt_fd = -1;
static int g_data_fd = -1;
static struct timpani_evt_shm* g_evt_shm;
static int g_evt_fd = -1;
static atomic_int g_adapter_publish;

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

static void* late_adapter_thread(void* argument)
{
    struct consumer_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "late_adapter", 0, 0, 0) == 0);
    ttsched_init();
    ctx->result = ttsched_release_source("source", 2);
    ctx->error_number = errno;
    return NULL;
}

static void* ordinary_tt_thread(void* argument)
{
    struct tt_context* ctx = argument;

    CHECK(prctl(PR_SET_NAME, "ordinary", 0, 0, 0) == 0);
    ttsched_init();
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
    while (!atomic_load(&fusion.initialized) || !atomic_load(&sink.initialized))
        usleep(100);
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

static void test_ordinary_tt_ignores_invalid_data(void)
{
    struct tt_context ctx = {.result = -999};
    pthread_t thread;
    const uint64_t saved_generation =
        timpani_data_ld64(&g_data_shm->header.schedule_generation);

    __atomic_store_n(&g_data_shm->header.schedule_generation, 0ULL,
                     __ATOMIC_RELEASE);
    CHECK(pthread_create(&thread, NULL, ordinary_tt_thread, &ctx) == 0);
    while (!atomic_load(&ctx.initialized)) usleep(100);
    CHECK(ttsched_shm_publish_release(g_tt_shm, 3, 333333333ULL) == 1U);
    CHECK(syscall(SYS_futex, (uint32_t*)&g_tt_shm->tasks[3].counter, FUTEX_WAKE,
                  1, NULL, NULL, 0) >= 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(ctx.result == 0);
    __atomic_store_n(&g_data_shm->header.schedule_generation, saved_generation,
                     __ATOMIC_RELEASE);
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

static void test_same_generation_role_publication(void)
{
    struct tt_context ctx = {.result = -999};
    pthread_t thread;

    __atomic_store_n(&g_data_shm->header.magic, 0U, __ATOMIC_RELEASE);
    CHECK(pthread_create(&thread, NULL, ordinary_tt_thread, &ctx) == 0);
    while (!atomic_load(&ctx.initialized)) usleep(100);
    usleep(10000);
    g_data_shm->header.n_pipeline_tasks = 4;
    g_data_shm->header.schedule_generation = 2;
    g_data_shm->header.publication_generation = 2;
    g_data_shm->pipeline[3].execution_model = TIMPANI_DATA_EXEC_TT;
    g_data_shm->pipeline[3].num_out_edges = 1;
    g_data_shm->pipeline[3].required_mask = 0;
    g_data_shm->pipeline[3].out_edges[0].dst_slot_idx = 1;
    g_data_shm->pipeline[3].out_edges[0].bit_idx = 0;
    g_data_shm->pipeline[3].ready_state =
        timpani_data_source_word(1, TIMPANI_DATA_SOURCE_STATE_PUBLISHED);
    __atomic_store_n(&g_data_shm->header.magic, TIMPANI_DATA_MAGIC,
                     __ATOMIC_RELEASE);
    CHECK(ttsched_shm_publish_release(g_tt_shm, 3, 555555555ULL) == 2U);
    CHECK(syscall(SYS_futex, (uint32_t*)&g_tt_shm->tasks[3].counter, FUTEX_WAKE,
                  1, NULL, NULL, 0) >= 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(ctx.result == 0);
    g_data_shm->header.n_pipeline_tasks = 3;
    g_data_shm->pipeline[3].ready_state = 0;
}

static void test_protocol_exclusion(void)
{
    struct timpani_evt_event event;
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
    CHECK(timpani_evt_shm_format(g_evt_shm, 1) == 0);
    CHECK(timpani_evt_shm_pin(g_evt_shm, 0, "eventonly") == 0);
    CHECK(timpani_evt_shm_activate(g_evt_shm, 0, 1000, 0, 1, 1) == 0);

    ttsched_init();
    CHECK(ttsched_data_metadata(&model, NULL) == 0);

    CHECK(timpani_evt_shm_pin(g_evt_shm, 1, "source") == 0);
    CHECK(timpani_evt_shm_activate(g_evt_shm, 1, 1000, 0, 1, 1) == 0);
    ttsched_init();
    CHECK(ttsched_wait_next_period() == -1);
    CHECK(errno == EEXIST);
    timpani_evt_init();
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

    CHECK(pthread_create(&thread, NULL, ordinary_tt_thread, &ctx) == 0);
    while (!atomic_load(&ctx.initialized)) usleep(100);
    usleep(10000);
    publishing = ttsched_shm_begin_publish(g_tt_shm);
    g_data_shm->header.n_pipeline_tasks = 4;
    g_data_shm->header.schedule_generation = 4;
    g_data_shm->header.publication_generation = 4;
    g_data_shm->pipeline[3].execution_model = TIMPANI_DATA_EXEC_TT;
    g_data_shm->pipeline[3].num_out_edges = 1;
    g_data_shm->pipeline[3].required_mask = 0;
    g_data_shm->pipeline[3].out_edges[0].dst_slot_idx = 1;
    g_data_shm->pipeline[3].out_edges[0].bit_idx = 0;
    g_data_shm->pipeline[3].ready_state =
        timpani_data_source_word(1, TIMPANI_DATA_SOURCE_STATE_FREE);
    CHECK(ttsched_shm_end_publish(g_tt_shm, publishing) == 4U);
    CHECK(ttsched_shm_publish_release(g_tt_shm, 3, 444444444ULL) == 3U);
    CHECK(syscall(SYS_futex, (uint32_t*)&g_tt_shm->tasks[3].counter, FUTEX_WAKE,
                  1, NULL, NULL, 0) >= 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(ctx.result == -1);
    if (ctx.error_number != ESTALE)
        fprintf(stderr, "role refresh errno=%d\n", ctx.error_number);
    CHECK(ctx.error_number == ESTALE);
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
    while (!atomic_load(&authorized.initialized)) usleep(100);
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
    test_ordinary_tt_ignores_invalid_data();
    test_pending_tt_source();
    test_invalid_arguments_and_mask();
    test_source_authorization();
    test_stale_pair();
    test_initial_publication_is_retryable();
    test_tt_wait_retries_behind_release();
    test_wait_rechecks_pair();
    test_same_generation_role_publication();
    test_protocol_exclusion();
    test_role_reclassification();
    destroy_objects();
    puts("sample-apps 009 protocol tests passed");
    return 0;
}
