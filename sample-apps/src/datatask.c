// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "libttsched.h"
#include "timpani_data_shm_proto.h"
#include "ttsched_shm.h"

#define APP_NAME "datatask"
#define NS_PER_US 1000ULL
#define NS_PER_MS 1000000ULL
#define NS_PER_SEC 1000000000ULL
#define DEFAULT_PERIOD_US 10000ULL
#define DEFAULT_WORK_US 1000ULL
#define MAX_TASK_NAME 15U
#define MAX_TIME_US 10000000ULL
#define MAX_DURATION_S 86400ULL
#define MAX_COUNT 1000000000ULL
#define PAYLOAD_MAGIC 0x5041594cU
#define PAYLOAD_VERSION 2U
#define PAYLOAD_MAX_SLOTS 1024U
#define PAYLOAD_MAX_PRODUCERS 16U
#define DEFAULT_STARTUP_TIMEOUT_S 30ULL
#define STARTUP_POLL_NS 10000000ULL

enum data_role { ROLE_SOURCE, ROLE_SUCCESSOR, ROLE_SINK };
enum data_class { CLASS_TT, CLASS_CBS };
enum fault_mode {
    FAULT_NONE,
    FAULT_DUPLICATE,
    FAULT_STALE,
    FAULT_FUTURE,
    FAULT_LATE_READY,
    FAULT_OVERFLOW,
};

struct payload_slot {
    uint32_t version;
    uint32_t token;
    uint64_t producer_id;
    uint64_t value;
    uint64_t checksum;
};

struct payload_object {
    uint32_t magic;
    uint32_t version;
    uint32_t history_depth;
    uint32_t producer_count;
    uint64_t producer_ids[PAYLOAD_MAX_PRODUCERS];
    struct payload_slot slots[PAYLOAD_MAX_SLOTS];
};

struct options {
    const char* name;
    const char* payload_name;
    enum data_role role;
    enum data_class expected_class;
    uint64_t period_us;
    uint64_t work_us;
    uint64_t expected_deadline_us;
    uint64_t source_id;
    uint64_t duration_s;
    uint64_t count;
    uint64_t payload_slots;
    uint64_t startup_timeout_s;
    uint64_t stats_interval_ms;
    uint64_t payload_producers[PAYLOAD_MAX_PRODUCERS];
    uint64_t expected_payload_sources[PAYLOAD_MAX_PRODUCERS];
    uint32_t payload_producer_count;
    uint32_t expected_payload_source_count;
    enum fault_mode fault;
};

struct stats {
    uint64_t released;
    uint64_t claimed;
    uint64_t signaled;
    uint64_t waited;
    uint64_t completed;
    uint64_t duplicate_errors;
    uint64_t stale_errors;
    uint64_t future_errors;
    uint64_t overflow_errors;
    uint64_t payload_errors;
    uint64_t min_ns;
    uint64_t max_ns;
    uint64_t total_ns;
};

static struct options g_options = {
    .name = "data_task",
    .role = ROLE_SUCCESSOR,
    .expected_class = CLASS_TT,
    .period_us = DEFAULT_PERIOD_US,
    .work_us = DEFAULT_WORK_US,
    .payload_slots = 2,
    .payload_name = "/timpani_data_payload",
    .startup_timeout_s = DEFAULT_STARTUP_TIMEOUT_S,
    .stats_interval_ms = 1000,
};

static struct payload_object* g_payload;
static int g_payload_fd = -1;
static volatile struct timpani_data_shm* g_observed_data;
static volatile struct timpani_ttsched_shm* g_observed_tt;
static int g_observed_data_fd = -1;
static int g_observed_tt_fd = -1;
static int g_observed_slot = -1;

static uint64_t clock_ns(clockid_t id)
{
    struct timespec now;

    if (clock_gettime(id, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * NS_PER_SEC + (uint64_t)now.tv_nsec;
}

static void sleep_ns(uint64_t delay_ns)
{
    struct timespec request;

    request.tv_sec = (time_t)(delay_ns / NS_PER_SEC);
    request.tv_nsec = (long)(delay_ns % NS_PER_SEC);
    while (nanosleep(&request, &request) != 0 && errno == EINTR) {
    }
}

static void burn_ns(uint64_t duration_ns)
{
    const uint64_t until = clock_ns(CLOCK_THREAD_CPUTIME_ID) + duration_ns;
    volatile uint64_t value = 0;

    while (clock_ns(CLOCK_THREAD_CPUTIME_ID) < until) value = value * 33U + 17U;
    (void)value;
}

static int parse_u64(const char* value, uint64_t min, uint64_t max,
                     uint64_t* result)
{
    char* end;
    unsigned long long parsed;

    if (!value || value[0] == '\0') return -1;
    errno = 0;
    parsed = strtoull(value, &end, 10);
    if (errno != 0 || *end != '\0' || parsed < min || parsed > max) return -1;
    *result = (uint64_t)parsed;
    return 0;
}

static const char* role_name(enum data_role role)
{
    switch (role) {
        case ROLE_SOURCE:
            return "source";
        case ROLE_SUCCESSOR:
            return "successor";
        case ROLE_SINK:
            return "sink";
    }
    return "unknown";
}

static const char* class_name(enum data_class value)
{
    return value == CLASS_TT ? "tt" : "cbs";
}

static int parse_role(const char* value)
{
    if (strcmp(value, "source") == 0)
        g_options.role = ROLE_SOURCE;
    else if (strcmp(value, "successor") == 0)
        g_options.role = ROLE_SUCCESSOR;
    else if (strcmp(value, "sink") == 0)
        g_options.role = ROLE_SINK;
    else
        return -1;
    return 0;
}

static int parse_class(const char* value)
{
    if (strcmp(value, "tt") == 0)
        g_options.expected_class = CLASS_TT;
    else if (strcmp(value, "cbs") == 0)
        g_options.expected_class = CLASS_CBS;
    else
        return -1;
    return 0;
}

static int parse_fault(const char* value)
{
    if (strcmp(value, "none") == 0)
        g_options.fault = FAULT_NONE;
    else if (strcmp(value, "duplicate") == 0)
        g_options.fault = FAULT_DUPLICATE;
    else if (strcmp(value, "stale") == 0)
        g_options.fault = FAULT_STALE;
    else if (strcmp(value, "future") == 0)
        g_options.fault = FAULT_FUTURE;
    else if (strcmp(value, "late-ready") == 0)
        g_options.fault = FAULT_LATE_READY;
    else if (strcmp(value, "overflow") == 0)
        return -1;
    else
        return -1;
    return 0;
}

static void usage(const char* argv0)
{
    fprintf(
        stderr,
        "Usage: %s --name NAME --role source|successor|sink "
        "--expect-class tt|cbs [options]\n"
        "  --period-us N              CBS source release period (default "
        "10000)\n"
        "  --work-us N                processing burn time (default 1000)\n"
        "  --expect-deadline-us N     assertion against the published 011 "
        "deadline\n"
        "  --source-id N              payload source id\n"
        "  --duration-s N | --count N stop condition\n"
        "  --payload-slots N          token history depth\n"
        "  --payload-name /name       application-owned POSIX SHM name\n"
        "  --payload-producer ID       repeat for the ordered producer set\n"
        "  --expect-payload-source ID repeat for expected predecessors\n"
        "  --startup-timeout-s N      bounded schedule startup wait\n"
        "  --stats-interval-ms N      statistics interval\n"
        "  --fault-mode MODE          duplicate|stale|future|late-ready\n",
        argv0);
}

static int parse_options(int argc, char** argv)
{
    static const struct option long_options[] = {
        {"name", required_argument, NULL, 'n'},
        {"role", required_argument, NULL, 'r'},
        {"expect-class", required_argument, NULL, 'c'},
        {"period-us", required_argument, NULL, 'p'},
        {"work-us", required_argument, NULL, 'w'},
        {"expect-deadline-us", required_argument, NULL, 'd'},
        {"source-id", required_argument, NULL, 'i'},
        {"duration-s", required_argument, NULL, 's'},
        {"count", required_argument, NULL, 'k'},
        {"payload-slots", required_argument, NULL, 'l'},
        {"payload-name", required_argument, NULL, 'P'},
        {"payload-producer", required_argument, NULL, 1000},
        {"expect-payload-source", required_argument, NULL, 1001},
        {"startup-timeout-s", required_argument, NULL, 1002},
        {"stats-interval-ms", required_argument, NULL, 'm'},
        {"fault-mode", required_argument, NULL, 'f'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    int option;

    while ((option = getopt_long(argc, argv, "n:r:c:p:w:d:i:s:k:l:P:m:f:h",
                                 long_options, NULL)) != -1) {
        switch (option) {
            case 'n':
                if (strlen(optarg) == 0 || strlen(optarg) > MAX_TASK_NAME)
                    return -1;
                g_options.name = optarg;
                break;
            case 'r':
                if (parse_role(optarg) != 0) return -1;
                break;
            case 'c':
                if (parse_class(optarg) != 0) return -1;
                break;
            case 'p':
                if (parse_u64(optarg, 1, MAX_TIME_US, &g_options.period_us) !=
                    0)
                    return -1;
                break;
            case 'w':
                if (parse_u64(optarg, 0, MAX_TIME_US, &g_options.work_us) != 0)
                    return -1;
                break;
            case 'd':
                if (parse_u64(optarg, 1, MAX_TIME_US,
                              &g_options.expected_deadline_us) != 0)
                    return -1;
                break;
            case 'i':
                if (parse_u64(optarg, 0, UINT64_MAX, &g_options.source_id) != 0)
                    return -1;
                break;
            case 's':
                if (parse_u64(optarg, 1, MAX_DURATION_S,
                              &g_options.duration_s) != 0)
                    return -1;
                break;
            case 'k':
                if (parse_u64(optarg, 1, MAX_COUNT, &g_options.count) != 0)
                    return -1;
                break;
            case 'l':
                if (parse_u64(optarg, 1, PAYLOAD_MAX_SLOTS,
                              &g_options.payload_slots) != 0)
                    return -1;
                break;
            case 'P':
                if (!optarg || optarg[0] != '/') return -1;
                g_options.payload_name = optarg;
                break;
            case 1000: {
                uint64_t id;
                if (g_options.payload_producer_count >= PAYLOAD_MAX_PRODUCERS ||
                    parse_u64(optarg, 0, UINT64_MAX, &id) != 0)
                    return -1;
                g_options
                    .payload_producers[g_options.payload_producer_count++] = id;
                break;
            }
            case 1001: {
                uint64_t id;
                if (g_options.expected_payload_source_count >=
                        PAYLOAD_MAX_PRODUCERS ||
                    parse_u64(optarg, 0, UINT64_MAX, &id) != 0)
                    return -1;
                g_options.expected_payload_sources
                    [g_options.expected_payload_source_count++] = id;
                break;
            }
            case 1002:
                if (parse_u64(optarg, 1, 86400, &g_options.startup_timeout_s) !=
                    0)
                    return -1;
                break;
            case 'm':
                if (parse_u64(optarg, 1, 600000,
                              &g_options.stats_interval_ms) != 0)
                    return -1;
                break;
            case 'f':
                if (parse_fault(optarg) != 0) return -1;
                break;
            case 'h':
                usage(argv[0]);
                exit(0);
            default:
                return -1;
        }
    }
    if (g_options.payload_producer_count == 0U) {
        g_options.payload_producers[0] = g_options.source_id;
        g_options.payload_producer_count = 1U;
    }
    if (g_options.payload_slots * g_options.payload_producer_count >
        PAYLOAD_MAX_SLOTS)
        return -1;
    for (uint32_t i = 0; i < g_options.payload_producer_count; ++i) {
        for (uint32_t prior = 0; prior < i; ++prior)
            if (g_options.payload_producers[prior] ==
                g_options.payload_producers[i])
                return -1;
    }
    for (uint32_t i = 0; i < g_options.expected_payload_source_count; ++i) {
        uint32_t producer;
        for (uint32_t prior = 0; prior < i; ++prior)
            if (g_options.expected_payload_sources[prior] ==
                g_options.expected_payload_sources[i])
                return -1;
        for (producer = 0; producer < g_options.payload_producer_count;
             ++producer)
            if (g_options.payload_producers[producer] ==
                g_options.expected_payload_sources[i])
                break;
        if (producer == g_options.payload_producer_count) return -1;
    }
    if (g_options.role != ROLE_SOURCE &&
        g_options.expected_payload_source_count == 0U)
        return -1;
    if (g_options.role == ROLE_SOURCE &&
        g_options.expected_payload_source_count != 0U)
        return -1;
    if (g_options.role != ROLE_SINK) {
        uint32_t producer;
        for (producer = 0; producer < g_options.payload_producer_count;
             ++producer)
            if (g_options.payload_producers[producer] == g_options.source_id)
                break;
        if (producer == g_options.payload_producer_count) return -1;
    }
    if (g_options.duration_s == 0 && g_options.count == 0)
        g_options.count = 1000;
    return optind == argc ? 0 : -1;
}

static int init_dispatch_observer(void)
{
    struct stat data_status;
    struct stat tt_status;
    struct ttsched_snapshot snap;
    void* data_addr;
    void* tt_addr;

    g_observed_tt_fd = shm_open(TIMPANI_TTSCHED_SHM_NAME, O_RDONLY, 0);
    if (g_observed_tt_fd < 0) return -1;
    if (fstat(g_observed_tt_fd, &tt_status) != 0 ||
        tt_status.st_size < (off_t)sizeof(struct timpani_ttsched_shm))
        return -1;
    tt_addr = mmap(NULL, sizeof(struct timpani_ttsched_shm), PROT_READ,
                   MAP_SHARED, g_observed_tt_fd, 0);
    if (tt_addr == MAP_FAILED) return -1;
    g_observed_tt = tt_addr;
    if (!ttsched_shm_read(g_observed_tt, g_options.name, &snap) ||
        !snap.valid || snap.idx < 0)
        return -1;
    g_observed_slot = snap.idx;

    g_observed_data_fd = shm_open(TIMPANI_DATA_NAME, O_RDONLY, 0);
    if (g_observed_data_fd < 0) return -1;
    if (fstat(g_observed_data_fd, &data_status) != 0 ||
        data_status.st_size != (off_t)sizeof(struct timpani_data_shm))
        return -1;
    data_addr = mmap(NULL, sizeof(struct timpani_data_shm), PROT_READ,
                     MAP_SHARED, g_observed_data_fd, 0);
    if (data_addr == MAP_FAILED) return -1;
    g_observed_data = data_addr;
    return 0;
}

static uint64_t outgoing_dispatch_sum(void)
{
    const volatile struct timpani_data_slot* own;
    uint64_t sum = 0;

    if (!g_observed_data || g_observed_slot < 0) return UINT64_MAX;
    own = &g_observed_data->pipeline[g_observed_slot];
    for (uint16_t i = 0;
         i < own->num_out_edges && i < TIMPANI_DATA_MAX_OUT_EDGES; ++i) {
        const uint32_t slot = own->out_edges[i].dst_slot_idx;
        if (slot >= TIMPANI_DATA_MAX_TASKS) return UINT64_MAX;
        sum += timpani_data_ld32(
            &g_observed_data->pipeline[slot].dispatch_counter);
    }
    return sum;
}

static uint64_t payload_checksum(uint32_t token, uint64_t producer_id,
                                 uint64_t value)
{
    uint64_t hash = UINT64_C(1469598103934665603);

    hash = (hash ^ token) * UINT64_C(1099511628211);
    hash = (hash ^ producer_id) * UINT64_C(1099511628211);
    return (hash ^ value) * UINT64_C(1099511628211);
}

static uint32_t payload_producer_index(uint64_t producer_id)
{
    for (uint32_t i = 0; i < g_options.payload_producer_count; ++i)
        if (g_options.payload_producers[i] == producer_id) return i;
    return UINT32_MAX;
}

static int payload_header_matches(void)
{
    if (__atomic_load_n(&g_payload->magic, __ATOMIC_ACQUIRE) != PAYLOAD_MAGIC)
        return -1;
    if (g_payload->version != PAYLOAD_VERSION ||
        g_payload->history_depth != (uint32_t)g_options.payload_slots ||
        g_payload->producer_count != g_options.payload_producer_count)
        return -1;
    for (uint32_t i = 0; i < g_options.payload_producer_count; ++i)
        if (g_payload->producer_ids[i] != g_options.payload_producers[i])
            return -1;
    return 0;
}

static int map_payload_object(int writable, int created)
{
    struct stat status;

    if (fstat(g_payload_fd, &status) != 0) return -1;
    if (created) {
        if (ftruncate(g_payload_fd, sizeof(struct payload_object)) != 0)
            return -1;
    } else if (status.st_size == 0) {
        errno = ESTALE;
        return -1;
    } else if (status.st_size != (off_t)sizeof(struct payload_object)) {
        errno = ENOTSUP;
        return -1;
    }
    g_payload = mmap(NULL, sizeof(struct payload_object),
                     writable ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED,
                     g_payload_fd, 0);
    if (g_payload == MAP_FAILED) return -1;
    if (created) {
        memset(g_payload, 0, sizeof(*g_payload));
        g_payload->version = PAYLOAD_VERSION;
        g_payload->history_depth = (uint32_t)g_options.payload_slots;
        g_payload->producer_count = g_options.payload_producer_count;
        for (uint32_t i = 0; i < g_options.payload_producer_count; ++i)
            g_payload->producer_ids[i] = g_options.payload_producers[i];
        __atomic_store_n(&g_payload->magic, PAYLOAD_MAGIC, __ATOMIC_RELEASE);
        return 0;
    }
    if (__atomic_load_n(&g_payload->magic, __ATOMIC_ACQUIRE) != PAYLOAD_MAGIC) {
        errno = ESTALE;
        return -1;
    }
    if (g_payload->version != PAYLOAD_VERSION) {
        errno = ENOTSUP;
        return -1;
    }
    if (payload_header_matches() != 0) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int init_payload_object(void)
{
    const int writable = g_options.role != ROLE_SINK;
    int created = 0;
    int result;

    if (g_payload && g_payload != MAP_FAILED)
        munmap(g_payload, sizeof(struct payload_object));
    if (g_payload_fd >= 0) close(g_payload_fd);
    g_payload = NULL;
    g_payload_fd = -1;

    if (writable) {
        g_payload_fd =
            shm_open(g_options.payload_name, O_RDWR | O_CREAT | O_EXCL, 0660);
        if (g_payload_fd >= 0)
            created = 1;
        else if (errno == EEXIST)
            g_payload_fd = shm_open(g_options.payload_name, O_RDWR, 0660);
    } else {
        g_payload_fd = shm_open(g_options.payload_name, O_RDONLY, 0660);
    }
    if (g_payload_fd < 0) return -1;
    result = map_payload_object(writable, created);
    if (result == 0) return 0;
    {
        const int saved_errno = errno;
        if (g_payload && g_payload != MAP_FAILED) {
            munmap(g_payload, sizeof(struct payload_object));
            g_payload = NULL;
        }
        close(g_payload_fd);
        g_payload_fd = -1;
        if (created) shm_unlink(g_options.payload_name);
        errno = saved_errno;
    }
    return -1;
}

static uint32_t payload_slot_index(uint32_t token, uint64_t producer_id)
{
    const uint32_t producer_index = payload_producer_index(producer_id);

    return (token % g_payload->history_depth) * g_payload->producer_count +
           producer_index;
}

static int publish_payload(uint32_t token)
{
    const uint32_t slot_index = payload_slot_index(token, g_options.source_id);
    volatile struct payload_slot* slot = &g_payload->slots[slot_index];
    const uint64_t value =
        ((uint64_t)token << 32) | (uint32_t)g_options.source_id;

    if (payload_producer_index(g_options.source_id) == UINT32_MAX) {
        errno = EINVAL;
        return -1;
    }
    __atomic_store_n(&slot->version, 0U, __ATOMIC_SEQ_CST);
    __atomic_store_n(&slot->token, token, __ATOMIC_SEQ_CST);
    __atomic_store_n(&slot->producer_id, g_options.source_id, __ATOMIC_SEQ_CST);
    __atomic_store_n(&slot->value, value, __ATOMIC_SEQ_CST);
    __atomic_store_n(&slot->checksum,
                     payload_checksum(token, g_options.source_id, value),
                     __ATOMIC_SEQ_CST);
    __atomic_store_n(&slot->version, 1U, __ATOMIC_RELEASE);
    return 0;
}

static int validate_payload_source(uint32_t token, uint64_t producer_id)
{
    volatile struct payload_slot* slot;
    uint32_t version_before;
    uint32_t stored_token;
    uint64_t stored_producer;
    uint64_t value;
    uint64_t checksum;
    uint32_t version_after;

    if (payload_producer_index(producer_id) == UINT32_MAX) {
        errno = EINVAL;
        return -1;
    }
    slot = &g_payload->slots[payload_slot_index(token, producer_id)];
    version_before = __atomic_load_n(&slot->version, __ATOMIC_ACQUIRE);
    if ((version_before & 1U) == 0U) return -1;
    stored_token = __atomic_load_n(&slot->token, __ATOMIC_ACQUIRE);
    stored_producer = __atomic_load_n(&slot->producer_id, __ATOMIC_ACQUIRE);
    value = __atomic_load_n(&slot->value, __ATOMIC_ACQUIRE);
    checksum = __atomic_load_n(&slot->checksum, __ATOMIC_ACQUIRE);
    version_after = __atomic_load_n(&slot->version, __ATOMIC_ACQUIRE);
    if (version_before != version_after || stored_token != token ||
        stored_producer != producer_id ||
        checksum != payload_checksum(token, producer_id, value))
        return -1;
    return 0;
}

static int validate_payload(uint32_t token)
{
    for (uint32_t i = 0; i < g_options.expected_payload_source_count; ++i)
        if (validate_payload_source(token,
                                    g_options.expected_payload_sources[i]) != 0)
            return -1;
    return 0;
}

static void record_latency(struct stats* stats, uint64_t latency_ns)
{
    if (stats->min_ns == 0 || latency_ns < stats->min_ns)
        stats->min_ns = latency_ns;
    if (latency_ns > stats->max_ns) stats->max_ns = latency_ns;
    stats->total_ns += latency_ns;
}

static int should_stop(const struct stats* stats, uint64_t started_ns)
{
    if (g_options.count && stats->completed >= g_options.count) return 1;
    if (g_options.duration_s && clock_ns(CLOCK_MONOTONIC) - started_ns >=
                                    g_options.duration_s * NS_PER_SEC)
        return 1;
    return 0;
}

static int wait_for_token(uint32_t* token, uint64_t deadline_monotonic_ns)
{
    int rc = deadline_monotonic_ns
                 ? ttsched_wait_data_until(token, deadline_monotonic_ns)
                 : ttsched_wait_data(token);

    if (rc == 0) return 0;
    if (errno == EOVERFLOW || errno == ENOTSUP || errno == ESTALE ||
        errno == EACCES || errno == ENOENT)
        return -1;
    return -1;
}

static int validate_expected_deadline(uint64_t published_deadline_ns)
{
    uint64_t now_ns;
    uint64_t expected_deadline_ns;
    const uint64_t tolerance_ns = 2U * NS_PER_MS;

    if (!g_options.expected_deadline_us) return 0;
    if (published_deadline_ns == 0) {
        errno = ESTALE;
        return -1;
    }
    now_ns = clock_ns(CLOCK_TAI);
    if (now_ns >= published_deadline_ns) {
        errno = ESTALE;
        return -1;
    }
    expected_deadline_ns = g_options.expected_deadline_us * NS_PER_US;
    if (published_deadline_ns - now_ns > expected_deadline_ns + tolerance_ns) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int process_job(struct stats* stats, uint32_t token)
{
    const uint64_t started = clock_ns(CLOCK_MONOTONIC);

    if (g_options.fault == FAULT_LATE_READY)
        sleep_ns(g_options.work_us * NS_PER_US);
    burn_ns(g_options.work_us * NS_PER_US);
    if (g_options.role != ROLE_SINK && publish_payload(token) != 0) {
        ++stats->payload_errors;
        return -1;
    }

    if (g_options.role != ROLE_SINK) {
        uint32_t signal_token = token;

        if (g_options.fault == FAULT_STALE)
            signal_token = (uint32_t)(token - 1U);
        else if (g_options.fault == FAULT_FUTURE)
            signal_token = (uint32_t)(token + 1U);
        if ((g_options.fault == FAULT_STALE ||
             g_options.fault == FAULT_FUTURE)) {
            if (ttsched_signal_ready(signal_token) == 0) return -1;
            if (errno == ESTALE) {
                if (g_options.fault == FAULT_STALE)
                    ++stats->stale_errors;
                else
                    ++stats->future_errors;
            } else {
                ++stats->payload_errors;
            }
        }
        if (ttsched_signal_ready(token) != 0) return -1;
        ++stats->signaled;
        if (g_options.fault == FAULT_DUPLICATE) {
            const uint64_t before = outgoing_dispatch_sum();
            int duplicate_rc = ttsched_signal_ready(token);
            const int duplicate_errno = errno;
            const uint64_t after = outgoing_dispatch_sum();
            if (before == UINT64_MAX || after == UINT64_MAX ||
                before != after ||
                (duplicate_rc != 0 && duplicate_errno != EALREADY &&
                 duplicate_errno != ESTALE)) {
                ++stats->payload_errors;
                return -1;
            }
            ++stats->duplicate_errors;
        }
    } else if (g_options.fault == FAULT_DUPLICATE) {
        if (ttsched_signal_ready(token) != 0) {
            if (errno != EACCES) ++stats->payload_errors;
        } else {
            ++stats->duplicate_errors;
        }
    }
    ++stats->completed;
    record_latency(stats, clock_ns(CLOCK_MONOTONIC) - started);
    return 0;
}

static int run_cbs_source(struct stats* stats, uint64_t started_ns)
{
    uint32_t token = 0;
    uint64_t next = clock_ns(CLOCK_MONOTONIC);

    while (!should_stop(stats, started_ns)) {
        if (ttsched_release_source(g_options.name, token) != 0) return -1;
        ++stats->released;
        if (ttsched_current_job_token(&token) != 0) return -1;
        ++stats->claimed;
        if (process_job(stats, token) != 0) return -1;
        token = (uint32_t)(token + 1U);
        next += g_options.period_us * NS_PER_US;
        {
            const uint64_t now = clock_ns(CLOCK_MONOTONIC);
            if (next > now)
                sleep_ns(next - now);
            else
                next = now;
        }
    }
    return 0;
}

static int retryable_wait_error(int error)
{
    return error == EINTR || error == EAGAIN || error == ETIMEDOUT;
}

static int run_source(struct stats* stats, uint64_t started_ns)
{
    uint16_t actual_class;
    uint64_t published_deadline_ns = 0;
    uint32_t token = 0;

    if (ttsched_data_metadata(&actual_class, &published_deadline_ns) != 0)
        return -1;
    if (actual_class != (uint16_t)g_options.expected_class) {
        errno = EINVAL;
        return -1;
    }
    if (actual_class == CLASS_CBS) return run_cbs_source(stats, started_ns);
    const uint64_t stop_deadline_ns =
        g_options.duration_s ? started_ns + g_options.duration_s * NS_PER_SEC
                             : 0;
    while (!should_stop(stats, started_ns)) {
        const int wait_result =
            stop_deadline_ns ? ttsched_wait_next_period_until(stop_deadline_ns)
                             : ttsched_wait_next_period();
        if (wait_result != 0) {
            if (stop_deadline_ns && errno == EAGAIN &&
                clock_ns(CLOCK_MONOTONIC) >= stop_deadline_ns)
                return 0;
            const int wait_error = errno == 0 ? EAGAIN : errno;
            uint16_t checked_class;
            uint64_t checked_deadline = 0;
            if (ttsched_data_metadata(&checked_class, &checked_deadline) != 0) {
                const int metadata_error = errno;
                if (retryable_wait_error(metadata_error) ||
                    metadata_error == ENOENT) {
                    sleep_ns(STARTUP_POLL_NS);
                    continue;
                }
                return -1;
            }
            if (checked_class != (uint16_t)g_options.expected_class) {
                errno = EINVAL;
                return -1;
            }
            if (!retryable_wait_error(wait_error)) {
                errno = wait_error;
                return -1;
            }
            continue;
        }
        ++stats->released;
        if (ttsched_data_metadata(&actual_class, &published_deadline_ns) != 0 ||
            validate_expected_deadline(published_deadline_ns) != 0)
            return -1;
        if (ttsched_current_job_token(&token) != 0) return -1;
        ++stats->claimed;
        if (process_job(stats, token) != 0) return -1;
    }
    return 0;
}

static int run_consumer(struct stats* stats, uint64_t started_ns)
{
    uint16_t actual_class;
    uint64_t published_deadline_ns = 0;

    if (ttsched_data_metadata(&actual_class, &published_deadline_ns) != 0)
        return -1;
    if (actual_class != (uint16_t)g_options.expected_class) {
        errno = EINVAL;
        return -1;
    }
    const uint64_t stop_deadline_ns =
        g_options.duration_s ? started_ns + g_options.duration_s * NS_PER_SEC
                             : 0;
    while (!should_stop(stats, started_ns)) {
        uint32_t token;
        if (wait_for_token(&token, stop_deadline_ns) != 0) {
            if (errno == EAGAIN && stop_deadline_ns &&
                clock_ns(CLOCK_MONOTONIC) >= stop_deadline_ns)
                return 0;
            return -1;
        }
        if (g_options.expected_deadline_us && actual_class == CLASS_TT) {
            if (ttsched_data_metadata(&actual_class, &published_deadline_ns) !=
                    0 ||
                validate_expected_deadline(published_deadline_ns) != 0)
                return -1;
        }
        ++stats->waited;
        if (validate_payload(token) != 0) {
            ++stats->payload_errors;
            return -1;
        }
        if (process_job(stats, token) != 0) return -1;
    }
    return 0;
}

static int startup_ready(void)
{
    const uint64_t deadline =
        clock_ns(CLOCK_MONOTONIC) + g_options.startup_timeout_s * NS_PER_SEC;

    ttsched_init();
    for (;;) {
        uint16_t actual_class;
        uint64_t published_deadline = 0;
        int error;

        ttsched_refresh_protocol_probes();
        if (ttsched_data_metadata(&actual_class, &published_deadline) == 0) {
            if (actual_class != (uint16_t)g_options.expected_class) {
                errno = EINVAL;
                return -1;
            }
            if (init_payload_object() == 0) return 0;
            error = errno == 0 ? ESTALE : errno;
            if (error != ENOENT && error != ESTALE && error != EAGAIN) {
                errno = error;
                return -1;
            }
        } else {
            error = errno == 0 ? ESTALE : errno;
            if (error != ENOENT && error != EAGAIN && error != EINTR) {
                errno = error;
                return -1;
            }
        }
        if (clock_ns(CLOCK_MONOTONIC) >= deadline) {
            errno = ETIMEDOUT;
            return -1;
        }
        sleep_ns(STARTUP_POLL_NS);
    }
}

static void print_summary(const struct stats* stats)
{
    printf("role=%s class=%s released=%" PRIu64 " claimed=%" PRIu64
           " signaled=%" PRIu64 " waited=%" PRIu64 " completed=%" PRIu64
           " duplicate=%" PRIu64 " stale=%" PRIu64 " future=%" PRIu64
           " overflow=%" PRIu64 " payload_errors=%" PRIu64 " min_ns=%" PRIu64
           " mean_ns=%" PRIu64 " max_ns=%" PRIu64 " errno=%d\n",
           role_name(g_options.role), class_name(g_options.expected_class),
           stats->released, stats->claimed, stats->signaled, stats->waited,
           stats->completed, stats->duplicate_errors, stats->stale_errors,
           stats->future_errors, stats->overflow_errors, stats->payload_errors,
           stats->min_ns,
           stats->completed ? stats->total_ns / stats->completed : 0,
           stats->max_ns, errno);
}

int main(int argc, char** argv)
{
    struct stats stats = {0};
    uint64_t started_ns;
    int rc;

    if (parse_options(argc, argv) != 0) {
        usage(argv[0]);
        return 2;
    }
    if (pthread_setname_np(pthread_self(), g_options.name) != 0) return 2;
    if (startup_ready() != 0) return 2;
    if (init_dispatch_observer() != 0) return 2;
    started_ns = clock_ns(CLOCK_MONOTONIC);
    rc = g_options.role == ROLE_SOURCE ? run_source(&stats, started_ns)
                                       : run_consumer(&stats, started_ns);
    print_summary(&stats);
    if (g_payload && g_payload != MAP_FAILED)
        munmap(g_payload, sizeof(struct payload_object));
    if (g_payload_fd >= 0) close(g_payload_fd);
    if (g_observed_data && g_observed_data != MAP_FAILED)
        munmap((void*)g_observed_data, sizeof(struct timpani_data_shm));
    if (g_observed_tt && g_observed_tt != MAP_FAILED)
        munmap((void*)g_observed_tt, sizeof(struct timpani_ttsched_shm));
    if (g_observed_data_fd >= 0) close(g_observed_data_fd);
    if (g_observed_tt_fd >= 0) close(g_observed_tt_fd);
    return rc == 0 ? 0 : 1;
}
