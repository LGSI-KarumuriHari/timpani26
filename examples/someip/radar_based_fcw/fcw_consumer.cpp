/*
 * SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
 * SPDX-License-Identifier: MIT
 */

#include <pthread.h>
#include <timpani_evt.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vsomeip/vsomeip.hpp>

#include "calc_workload.h"
#include "spsc_ring.h"

/* Injected CPU time: above the 2 ms CBS budget but below the 5 ms deadline, so an unthrottled run is budget-exceeded only. */
#define FCW_BUDGET_EXCEED_MS 3
#define FCW_BUDGET_EXCEED_DEFAULT_EVERY 30
#define FCW_CBS_BUDGET_MS 2.0
#define FCW_CBS_DEADLINE_MS 5.0

/* Task id of the L2 worker = its thread name; timpani-n binds it by name. */
constexpr const char* CBS_TASK_NAME = "cbs_task";
/* Normal-policy helper that prints for the worker (max 15 chars). */
constexpr const char* LOG_THREAD_NAME = "fcw_log";

static std::shared_ptr<vsomeip::application> app;
static uint32_t overrun_ms = 0;
static uint32_t wakeup_delay_ms = 0;
/* 0 = off; N = every Nth processed event */
static uint32_t budget_exceed_every = 0;

struct RadarTarget {
    uint32_t seq;
    uint32_t id;
    float distance_meters;
    float velocity_mps;
};

enum class AlarmChange : uint8_t { NONE, ON, OFF };

/* Result of one Job, handed from cbs_task to fcw_log through frame_ring. */
struct FcwFrame {
    RadarTarget target;
    double wait_ms;
    double cpu_ms;
    double resp_ms;
    bool injected;
    bool alarm_active;
    AlarmChange alarm_change;
};

static timpani_evt_t event_source = TIMPANI_EVT_E_INACTIVE;
static SpscRing<FcwFrame> frame_ring;
static std::atomic<bool> log_stop{false};

static uint64_t clock_ns(clockid_t id) {
    struct timespec ts;
    clock_gettime(id, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

void signal_handler(int sig) {
    std::cout << "\n[fcw] Shutting down..." << std::endl;
    if (app) {
        app->stop();
    }
}

/* Burns the CPU time of one Job; true if an anomaly was injected. */
static bool burn_job_cpu(uint64_t processed)
{
    if (overrun_ms > 0) {
        run_nsqrt_for_cpu_ms(overrun_ms);
        return true;
    }
    if (budget_exceed_every > 0 && processed % budget_exceed_every == 0) {
        run_nsqrt_for_cpu_ms(FCW_BUDGET_EXCEED_MS);
        return true;
    }
    run_nsqrt_loops(FCW_CALC_LOOP_COUNT);
    return false;
}

/* FCW hysteresis: ON below 15 m while approaching, OFF above 18 m. */
static AlarmChange update_alarm(const RadarTarget& target, bool* alarm_active)
{
    if (!*alarm_active && target.distance_meters < 15.0f &&
        target.velocity_mps < 0.0f) {
        *alarm_active = true;
        return AlarmChange::ON;
    }
    if (*alarm_active && target.distance_meters > 18.0f) {
        *alarm_active = false;
        return AlarmChange::OFF;
    }
    return AlarmChange::NONE;
}

/* The work of one Job: no output, no blocking call, no allocation. */
static FcwFrame run_job(const timpani_evt_event& ev, uint64_t processed,
                        bool* alarm_active)
{
    const uint64_t start_ns = clock_ns(CLOCK_MONOTONIC);
    const uint64_t cpu0_ns = clock_ns(CLOCK_THREAD_CPUTIME_ID);

    FcwFrame f{};
    std::memcpy(&f.target, ev.payload, sizeof(f.target));
    f.injected = burn_job_cpu(processed);

    f.cpu_ms = (clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu0_ns) / 1e6;
    const uint64_t done_ns = clock_ns(CLOCK_MONOTONIC);
    f.wait_ms = (start_ns - ev.t_arr_ns) / 1e6;
    f.resp_ms = (done_ns - ev.t_arr_ns) / 1e6;
    f.alarm_change = update_alarm(f.target, alarm_active);
    f.alarm_active = *alarm_active;
    return f;
}

/* cbs_task: one Job per Event (wait, work, done), then one record for
 * fcw_log. The Job does no output and no network call. */
static void cbs_worker_loop()
{
    // The name selects the Event slot, so it is set before init.
    pthread_setname_np(pthread_self(), CBS_TASK_NAME);
    timpani_evt_init();

    uint64_t processed = 0;
    bool alarm_active = false;
    timpani_evt_event ev;
    for (;;) {
        const int rc = timpani_evt_wait(&ev);
        if (rc == TIMPANI_EVT_E_INACTIVE) {
            timpani_evt_init();  // not bound yet, daemon down or replaced
            continue;
        }
        if (rc != 0) {
            std::cerr << "[fcw] timpani_evt_wait failed: " << rc
                      << ", worker stops" << std::endl;
            return;
        }
        if (ev.len < sizeof(RadarTarget)) {
            timpani_evt_done(TIMPANI_EVT_DISCARDED);
            continue;
        }
        const FcwFrame f = run_job(ev, ++processed, &alarm_active);
        timpani_evt_done(TIMPANI_EVT_COMPLETED);
        frame_ring.push(f);  // full: dropped and counted, never blocks
    }
}

/* Prints the alarm change the Job decided, if any. */
static void print_alarm_change(const FcwFrame& f)
{
    if (f.alarm_change == AlarmChange::ON) {
        std::cout << "[fcw] >>> COLLISION ALERT ON  (distance "
                  << f.target.distance_meters << " m, velocity "
                  << f.target.velocity_mps << " m/s)" << std::endl;
    } else if (f.alarm_change == AlarmChange::OFF) {
        std::cout << "[fcw] <<< COLLISION ALERT OFF (distance "
                  << f.target.distance_meters << " m)" << std::endl;
    }
}

static void print_frame_line(const FcwFrame& f)
{
    std::cout << "[fcw] frame " << std::setw(5) << f.target.seq << " | "
              << std::fixed << std::setprecision(2) << std::setw(5)
              << f.target.distance_meters << " m" << " | "
              << (f.alarm_active ? "ALERT" : "SAFE ") << " | wait "
              << std::setw(5) << f.wait_ms << " ms" << " | cpu " << std::setw(5)
              << f.cpu_ms << " ms" << " | resp " << std::setw(6) << f.resp_ms
              << " ms" << (f.injected ? " | INJECTED" : "")
              << (f.cpu_ms > FCW_CBS_BUDGET_MS ? " | OVER_BUDGET" : "")
              << (f.resp_ms > FCW_CBS_DEADLINE_MS ? " | DEADLINE_MISS" : "")
              << std::endl;
}

/* fcw_log: prints the alarm changes and one line per processed frame. */
static void log_loop()
{
    pthread_setname_np(pthread_self(), LOG_THREAD_NAME);
    spsc_drain_until_stopped(frame_ring, log_stop, [](const FcwFrame& f) {
        print_alarm_change(f);
        print_frame_line(f);
    });
}

/* rx thread (not real-time): one Event per received ObstacleAlert. */
void on_obstacle_alert_received(const std::shared_ptr<vsomeip::message>& msg) {
    // First statement: the Event's arrival time, its deadline counts from here.
    const uint64_t t_arr_ns = clock_ns(CLOCK_MONOTONIC);

    auto payload = msg->get_payload();
    if (!payload || payload->get_length() < sizeof(RadarTarget)) {
        return;
    }
    if (wakeup_delay_ms > 0) {
        // Injected post delay: the Job starts late against its deadline.
        std::this_thread::sleep_for(std::chrono::milliseconds(wakeup_delay_ms));
    }

    // A rejected post is not retried: E_INACTIVE until timpani-n binds
    // cbs_task, E_FULL when 8 Events wait (timpani-n logs the overflow).
    (void)timpani_evt_post(event_source, t_arr_ns, payload->get_data(),
                           sizeof(RadarTarget), nullptr);
}

/* false: --help was printed, nothing to run. */
static bool parse_options(int argc, char* argv[])
{
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--overrun-ms" && i + 1 < argc) {
            overrun_ms = std::stoul(argv[++i]);
            std::cout << "[fcw] Overrun: every event burns "
                      << overrun_ms << " ms CPU (budget 2 ms)" << std::endl;
        } else if (arg == "--wakeup-delay-ms" && i + 1 < argc) {
            wakeup_delay_ms = std::stoul(argv[++i]);
            std::cout << "[fcw] Wakeup delay: " << wakeup_delay_ms
                      << " ms between arrival and post (deadline 5 ms)"
                      << std::endl;
        } else if (arg == "-be" || arg == "--budgetexceed") {
            budget_exceed_every = FCW_BUDGET_EXCEED_DEFAULT_EVERY;
            if (i + 1 < argc && std::isdigit(static_cast<unsigned char>(argv[i + 1][0]))) {
                budget_exceed_every = std::stoul(argv[++i]);
                if (budget_exceed_every == 0) budget_exceed_every = FCW_BUDGET_EXCEED_DEFAULT_EVERY;
            }
            std::cout << "[fcw] Budget exceed: every " << budget_exceed_every
                      << "th event burns " << FCW_BUDGET_EXCEED_MS << " ms CPU (budget 2 ms)" << std::endl;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: " << argv[0] << " [options]\n"
                      << "Options:\n"
                      << "  -h, --help        Show help\n"
                      << "  --overrun-ms <ms> Simulate thread execution "
                         "overhead (Default 0ms. Set >2 to test Throttling)\n"
                      << "  --wakeup-delay-ms <ms> Delay between arrival and "
                         "post; >3 makes the 5 ms deadline miss\n"
                      << "  -be, --budgetexceed [N] Every Nth processed event "
                         "(default 30) burns 3 ms CPU instead of ~1.5 ms\n";
            return false;
        }
    }
    return true;
}

/* Subscribes to ObstacleAlert and blocks until stop(); the rx thread of the
 * mock calls on_obstacle_alert_received(). */
static void run_someip_app()
{
    app = vsomeip::runtime::get()->create_application("fcw_consumer");
    app->init();

    app->register_state_handler([](vsomeip::state_type_e state) {
        if (state == vsomeip::state_type_e::ST_REGISTERED) {
            std::cout << "[fcw] Registered with SOME/IP routing manager; waiting for ObstacleAlert events..." << std::endl;
        } else {
            std::cout << "[fcw] Deregistered from SOME/IP routing manager" << std::endl;
        }
    });

    uint32_t service_id = 0x1024;
    uint32_t instance_id = 0x0001;
    uint32_t event_id = 0x8001;

    app->register_message_handler(service_id, instance_id, event_id, on_obstacle_alert_received);

    app->request_service(service_id, instance_id);
    app->subscribe(service_id, instance_id, event_id);

    app->start();
}

int main(int argc, char* argv[])
{
    if (!parse_options(argc, argv)) return 0;

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // The rx thread is the only poster of this source.
    event_source = timpani_evt_open(CBS_TASK_NAME);
    if (event_source < 0) {
        std::cerr << "[fcw] timpani_evt_open(" << CBS_TASK_NAME
                  << ") failed: " << event_source << std::endl;
        return 1;
    }
    std::cout << "[fcw] Event source opened: " << CBS_TASK_NAME
              << " (libtimpani_evt)" << std::endl;

    std::cout << "[fcw] CBS worker '" << CBS_TASK_NAME << "': budget "
              << FCW_CBS_BUDGET_MS << " ms, deadline " << FCW_CBS_DEADLINE_MS
              << " ms\n"
              << "[fcw] per frame: wait = arrival->start, cpu = CPU time used, "
                 "resp = arrival->done (includes throttling)"
              << std::endl;

    std::thread log_thread(log_loop);
    // No call wakes a worker blocked in timpani_evt_wait(), so it is never
    // joined; process exit ends it (as in sample-apps/src/evttask.c).
    std::thread(cbs_worker_loop).detach();

    run_someip_app();

    // fcw_log prints what is already in the ring, then ends; a record that
    // cbs_task pushes after this point is not printed.
    log_stop = true;
    log_thread.join();

    std::cout << "[fcw] Consumer terminated." << std::endl;
    return 0;
}
