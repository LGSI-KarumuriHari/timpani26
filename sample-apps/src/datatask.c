// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#define _GNU_SOURCE

#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include "libttsched.h"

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

struct options {
    const char* name;
    enum data_role role;
    enum data_class expected_class;
    uint64_t period_us;
    uint64_t work_us;
    uint64_t expected_deadline_us;
    uint64_t source_id;
    uint64_t duration_s;
    uint64_t count;
    uint64_t payload_slots;
    uint64_t stats_interval_ms;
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
    .stats_interval_ms = 1000,
};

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
    const uint64_t until = clock_ns(CLOCK_MONOTONIC) + duration_ns;
    volatile uint64_t value = 0;

    while (clock_ns(CLOCK_MONOTONIC) < until) value = value * 33U + 17U;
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
    fprintf(stderr,
            "Usage: %s --name NAME --role source|successor|sink "
            "--expect-class tt|cbs [options]\n"
            "  --period-us N              CBS source release period (default "
            "10000)\n"
            "  --work-us N                processing burn time (default 1000)\n"
            "  --expect-deadline-us N     assertion against the published 011 "
            "deadline\n"
            "  --source-id N              payload source id\n"
            "  --duration-s N | --count N stop condition\n"
            "  --payload-slots N          local payload pattern slot count\n"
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
        {"stats-interval-ms", required_argument, NULL, 'm'},
        {"fault-mode", required_argument, NULL, 'f'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    int option;

    while ((option = getopt_long(argc, argv, "n:r:c:p:w:d:i:s:k:l:m:f:h",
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
                if (parse_u64(optarg, 1, 1024, &g_options.payload_slots) != 0)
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
    if (g_options.duration_s == 0 && g_options.count == 0)
        g_options.count = 1000;
    return optind == argc ? 0 : -1;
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

static int wait_for_token(uint32_t* token)
{
    int rc = ttsched_wait_data(token);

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
    uint64_t pattern = ((uint64_t)token << 32) | g_options.source_id;

    if (g_options.role == ROLE_SOURCE || g_options.payload_slots != 0) {
        volatile uint64_t* payload = &pattern;
        (void)payload;
    }
    if (g_options.fault == FAULT_LATE_READY)
        sleep_ns(g_options.work_us * NS_PER_US);
    burn_ns(g_options.work_us * NS_PER_US);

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
            if (ttsched_signal_ready(token) == 0) return -1;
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
        if (next > clock_ns(CLOCK_MONOTONIC))
            sleep_ns(next - clock_ns(CLOCK_MONOTONIC));
        else
            next = clock_ns(CLOCK_MONOTONIC);
    }
    return 0;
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
    while (!should_stop(stats, started_ns)) {
        if (ttsched_wait_next_period() != 0) continue;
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
    while (!should_stop(stats, started_ns)) {
        uint32_t token;
        if (wait_for_token(&token) != 0) return -1;
        if (g_options.expected_deadline_us && actual_class == CLASS_TT) {
            if (ttsched_data_metadata(&actual_class, &published_deadline_ns) !=
                    0 ||
                validate_expected_deadline(published_deadline_ns) != 0)
                return -1;
        }
        ++stats->waited;
        if (process_job(stats, token) != 0) return -1;
    }
    return 0;
}

static void print_summary(const struct stats* stats)
{
    printf("role=%s class=%s released=%" PRIu64 " claimed=%" PRIu64
           " signaled=%" PRIu64 " waited=%" PRIu64 " completed=%" PRIu64
           " duplicate=%" PRIu64 " stale=%" PRIu64 " future=%" PRIu64
           " overflow=%" PRIu64 " payload_errors=%" PRIu64 " min_ns=%" PRIu64
           " p50_ns=%" PRIu64 " p95_ns=%" PRIu64 " p99_ns=%" PRIu64
           " max_ns=%" PRIu64 " errno=%d\n",
           role_name(g_options.role), class_name(g_options.expected_class),
           stats->released, stats->claimed, stats->signaled, stats->waited,
           stats->completed, stats->duplicate_errors, stats->stale_errors,
           stats->future_errors, stats->overflow_errors, stats->payload_errors,
           stats->min_ns,
           stats->completed ? stats->total_ns / stats->completed : 0,
           stats->max_ns, stats->max_ns, stats->max_ns, errno);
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
    ttsched_init();
    started_ns = clock_ns(CLOCK_MONOTONIC);
    rc = g_options.role == ROLE_SOURCE ? run_source(&stats, started_ns)
                                       : run_consumer(&stats, started_ns);
    print_summary(&stats);
    return rc == 0 ? 0 : 1;
}
