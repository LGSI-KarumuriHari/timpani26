/*
 * SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
 * SPDX-License-Identifier: MIT
 */

#include <libttsched.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <timpani_rt.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vsomeip/vsomeip.hpp>

#include "calc_workload.h"
#include "spsc_ring.h"

/* Same real-time signal number as sample-apps/src/sample_apps.h's SIGNO_TT,
 * used here for our own local timer_create+sigwait period fallback. */
#define TT_LOCAL_TIMER_SIGNO (__SIGRTMIN + 2)

/* Radar-side detection range; must exceed the FCW alarm-off distance (18 m) so the
 * consumer still receives the events it needs to clear the alarm. */
#define ALERT_RANGE_M 15.0f

#define TT_WCET_MS 2.0
#define TT_DEADLINE_MS 20.0
#define TT_JITTER_LIMIT_MS 1.0 /* L1 execution-jitter target */

/* Normal-policy thread that sends and prints for tt_task (<= 15 chars). */
constexpr const char* TX_THREAD_NAME = "radar_tx";
constexpr uint32_t SERVICE_ID = 0x1024;
constexpr uint32_t INSTANCE_ID = 0x0001;
constexpr uint32_t EVENT_ID = 0x8001;

static uint64_t clock_ns(clockid_t id) {
    struct timespec ts;
    clock_gettime(id, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static std::shared_ptr<vsomeip::application> app;
static std::atomic<bool> run_producer{true};

void signal_handler(int sig) {
    std::cout << "\n[mock_radar_producer] Shutting down..." << std::endl;
    run_producer = false;
    if (app) {
        app->stop();
    }
}

struct RadarTarget {
    uint32_t seq;
    uint32_t id;
    float distance_meters;
    float velocity_mps;
};

enum class Reversal : uint8_t { NONE, CLOSEST, FURTHEST };

/* State of the simulated target, owned by the TT thread. */
struct RadarModel {
    uint32_t seq = 0;
    float distance = 30.0f;
    float direction = -1.0f;  // Approaching
    bool in_alert_range = false;
};

/* Result of one TT Job, handed to radar_tx through frame_ring. */
struct RadarFrame {
    RadarTarget target;
    double period_ms;
    double jitter_ms;
    double cpu_ms;
    double resp_ms;
    Reversal reversal;
    bool detected;
    bool range_changed;
};

static SpscRing<RadarFrame> frame_ring;
static std::atomic<bool> tx_stop{false};

/* Moves the target one frame along its approach and retreat cycle. */
static Reversal advance_target(RadarModel& m)
{
    m.distance += m.direction * 0.5f;  // Decreases/increases by 0.5m per frame
    if (m.distance <= 4.0f) {
        m.distance = 4.0f;
        m.direction = 1.0f;  // Target starts moving away
        return Reversal::CLOSEST;
    }
    if (m.distance >= 35.0f) {
        m.distance = 35.0f;
        m.direction = -1.0f;  // Target starts approaching
        return Reversal::FURTHEST;
    }
    return Reversal::NONE;
}

/* The computing part of one TT Job: no output, no send, no allocation. */
static RadarFrame compute_frame(RadarModel& m, uint32_t tt_overrun_ms)
{
    // Simulated per-period computation that must be scheduled/budgeted
    // by timpani-n (sched_ext), standing in for the workload's runtime.
    run_nsqrt_loops(FCW_CALC_LOOP_COUNT);
    if (tt_overrun_ms > 0) run_nsqrt_for_cpu_ms(tt_overrun_ms);

    RadarFrame f{};
    f.reversal = advance_target(m);
    // Simulated relative velocity: 25 m/s in the direction of motion.
    f.target = RadarTarget{m.seq++, 101, m.distance, m.direction * 25.0f};
    // Only detections are sent to FCW.
    f.detected = m.distance < ALERT_RANGE_M;
    f.range_changed = f.detected != m.in_alert_range;
    m.in_alert_range = f.detected;
    return f;
}

/* Waits for the next TT period. false: no period this time, try again. */
static bool wait_next_frame(bool burst_mode, const sigset_t& sig_set)
{
    if (burst_mode) {
        int sig;
        return sigwait(&sig_set, &sig) == 0;
    }
    // Not ready (SHM or slot): skip the period, same as sample_apps -b.
    return ttsched_wait_next_period() == 0;
}

/* --burst-ms (MIT anomaly injection) is the only case where the period is
 * NOT driven by timpani-n; it uses a local timer + sigwait instead. */
static bool start_burst_timer(uint32_t interval_ms)
{
    timer_t local_timer;
    sigevent sev{};
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo = TT_LOCAL_TIMER_SIGNO;
    sev.sigev_value.sival_ptr = &local_timer;
    if (timer_create(CLOCK_MONOTONIC, &sev, &local_timer) != 0) return false;

    itimerspec its{};
    its.it_value.tv_sec = interval_ms / 1000;
    its.it_value.tv_nsec = (interval_ms % 1000) * 1000000L;
    its.it_interval = its.it_value;
    return timer_settime(local_timer, 0, &its, nullptr) == 0;
}

/* tt_task: one TT Job per period. It only computes and pushes one record;
 * radar_tx sends and prints it (no network or output in a real-time Job). */
static void tt_loop(uint32_t interval_ms, uint32_t tt_overrun_ms)
{
    timpani_tt_register("radar_workload", "tt_task");

    const bool burst_mode = (interval_ms != 20);
    sigset_t sig_set;
    sigemptyset(&sig_set);
    sigaddset(&sig_set, TT_LOCAL_TIMER_SIGNO);
    if (burst_mode && !start_burst_timer(interval_ms)) {
        std::cerr << "[radar] cannot start the --burst-ms timer" << std::endl;
        return;
    }

    RadarModel model;
    uint64_t prev_wake_ns = 0;
    while (run_producer) {
        if (!wait_next_frame(burst_mode, sig_set)) continue;
        const uint64_t wake_ns = clock_ns(CLOCK_MONOTONIC);
        const uint64_t cpu0_ns = clock_ns(CLOCK_THREAD_CPUTIME_ID);

        RadarFrame f = compute_frame(model, tt_overrun_ms);

        const bool have_period = prev_wake_ns != 0;
        f.period_ms = have_period ? (wake_ns - prev_wake_ns) / 1e6 : 0.0;
        f.jitter_ms = have_period ? f.period_ms - interval_ms : 0.0;
        prev_wake_ns = wake_ns;
        f.cpu_ms = (clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu0_ns) / 1e6;
        f.resp_ms = (clock_ns(CLOCK_MONOTONIC) - wake_ns) / 1e6;
        frame_ring.push(f);  // full: dropped and counted, never blocks
    }
}

static void print_frame_events(const RadarFrame& f)
{
    if (f.reversal == Reversal::CLOSEST) {
        std::cout << "[radar] Target closest. Reversing direction."
                  << std::endl;
    } else if (f.reversal == Reversal::FURTHEST) {
        std::cout << "[radar] Target furthest. Reversing direction."
                  << std::endl;
    }
    if (f.range_changed) {
        std::cout << (f.detected ? "[radar] Obstacle within alert range -> "
                                   "publishing ObstacleAlert."
                                 : "[radar] Obstacle cleared alert range -> "
                                   "publishing stopped.")
                  << std::endl;
    }
}

static void print_frame_line(const RadarFrame& f)
{
    std::cout << "[radar] frame " << std::setw(5) << f.target.seq << " | "
              << std::fixed << std::setprecision(2) << std::setw(5)
              << f.target.distance_meters << " m" << " | "
              << (f.detected ? "PUBLISH" : "-      ") << " | period "
              << std::setw(6) << f.period_ms << " ms" << " | jitter "
              << std::showpos << std::setw(6) << f.jitter_ms << std::noshowpos
              << " ms" << " | cpu " << std::setw(5) << f.cpu_ms << " ms"
              << " | resp " << std::setw(6) << f.resp_ms << " ms"
              << (std::abs(f.jitter_ms) > TT_JITTER_LIMIT_MS ? " | JITTER" : "")
              << (f.cpu_ms > TT_WCET_MS ? " | OVER_WCET" : "")
              << (f.resp_ms > TT_DEADLINE_MS ? " | DEADLINE_MISS" : "")
              << std::endl;
}

/* radar_tx: sends each detection over SOME/IP and prints every frame. */
static void tx_loop()
{
    pthread_setname_np(pthread_self(), TX_THREAD_NAME);
    spsc_drain_until_stopped(frame_ring, tx_stop, [](const RadarFrame& f) {
        print_frame_events(f);
        if (f.detected) {
            auto payload = vsomeip::runtime::get()->create_payload();
            payload->set_data(reinterpret_cast<const uint8_t*>(&f.target),
                              sizeof(f.target));
            app->notify(SERVICE_ID, INSTANCE_ID, EVENT_ID, payload);
        }
        print_frame_line(f);
    });
}

struct ProducerOptions {
    uint32_t interval_ms = 20;  // Default 20ms radar scan period
    uint32_t tt_overrun_ms = 0;
};

/* false: --help was printed, nothing to run. */
static bool parse_options(int argc, char* argv[], ProducerOptions* opt)
{
    uint32_t& interval_ms = opt->interval_ms;
    uint32_t& tt_overrun_ms = opt->tt_overrun_ms;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--tt-overrun-ms" && i + 1 < argc) {
            tt_overrun_ms = std::stoul(argv[++i]);
            std::cout << "[mock_radar_producer] Injected TT overrun: +" << tt_overrun_ms << " ms CPU per period" << std::endl;
        } else if (arg == "--burst-ms" && i + 1 < argc) {
            interval_ms = std::stoul(argv[++i]);
            std::cout << "[mock_radar_producer] MIT Violation Mode: Scan "
                         "interval set to "
                      << interval_ms << " ms" << std::endl;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: " << argv[0] << " [options]\n"
                      << "Options:\n"
                      << "  -h, --help        Show help\n"
                      << "  --burst-ms <ms>   Set scan period (Default 20ms. Lower to test MIT Violation)\n"
                      << "  --tt-overrun-ms <ms> Extra CPU per period; >18 exceeds the 20ms TT deadline (FAULT_DMISS)\n";
            return false;
        }
    }
    return true;
}

static void print_banner(uint32_t interval_ms)
{
    if (interval_ms == 20) {
        std::cout
            << "[radar] Using ttsched futex wakeup (/timpani_ttsched SHM)..."
            << std::endl;
    }
    std::cout << "[radar] per frame: period = wake-to-wake, jitter = period - "
              << interval_ms
              << " ms, cpu = CPU time used, resp = wake->hand-over to "
              << TX_THREAD_NAME << " (send and print run there)" << std::endl;
}

int main(int argc, char* argv[])
{
    ProducerOptions opt;
    if (!parse_options(argc, argv, &opt)) return 0;

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // Block our local periodic-timer signal in this (main) thread BEFORE
    // spawning the other threads, so they inherit the blocked mask.
    // Linux delivers a process-targeted timer_create() signal to whichever
    // thread does not have it blocked, so it must stay blocked everywhere
    // except where tt_task calls sigwait() for it.
    sigset_t tt_sig_set;
    sigemptyset(&tt_sig_set);
    sigaddset(&tt_sig_set, TT_LOCAL_TIMER_SIGNO);
    pthread_sigmask(SIG_BLOCK, &tt_sig_set, nullptr);

    // Initialize TIMPANI real-time library for L1 TT simulation
    timpani_rt_init();

    app = vsomeip::runtime::get()->create_application("mock_radar_producer");
    app->init();

    // Offer service 0x1024 (RadarService), instance 0x0001
    app->offer_service(SERVICE_ID, INSTANCE_ID);

    // Offer event 0x8001 (ObstacleAlert)
    app->offer_event(SERVICE_ID, INSTANCE_ID, EVENT_ID, {0x8001},
                     vsomeip::event_type_e::ET_EVENT);

    print_banner(opt.interval_ms);
    std::cout << "[mock_radar_producer] Starting L1 TT publishing thread..." << std::endl;

    std::thread tx_thread(tx_loop);
    std::thread publish_thread(tt_loop, opt.interval_ms, opt.tt_overrun_ms);

    app->start(); // Blocks main thread

    if (publish_thread.joinable()) {
        publish_thread.join();
    }
    tx_stop = true;  // after the join: radar_tx prints every pushed frame
    tx_thread.join();

    std::cout << "[mock_radar_producer] Producer terminated." << std::endl;
    return 0;
}
