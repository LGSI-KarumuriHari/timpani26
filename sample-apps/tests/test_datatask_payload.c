// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#define _GNU_SOURCE
#define main datatask_program_main
#include "../src/datatask.c"
#undef main

#include <sys/wait.h>

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                    #condition);                                               \
            exit(1);                                                           \
        }                                                                      \
    } while (0)

static void configure_payload_test(const char* name, uint64_t source_id,
                                   enum data_role role)
{
    memset(&g_options, 0, sizeof(g_options));
    g_options.name = "payload_test";
    g_options.payload_name = name;
    g_options.role = role;
    g_options.expected_class = CLASS_CBS;
    g_options.source_id = source_id;
    g_options.payload_slots = 4;
    g_options.startup_timeout_s = 5;
    g_options.payload_producers[0] = 1;
    g_options.payload_producers[1] = 2;
    g_options.payload_producer_count = 2;
}

static void child_publish(const char* name, uint64_t source_id, int ready_fd)
{
    char start;

    configure_payload_test(name, source_id, ROLE_SOURCE);
    CHECK(read(ready_fd, &start, 1) == 1);
    while (init_payload_object() != 0) {
        CHECK(errno == ESTALE || errno == EEXIST);
        sleep_ns(1000000ULL);
    }
    CHECK(publish_payload(7) == 0);
    if (g_payload && g_payload != MAP_FAILED)
        munmap(g_payload, sizeof(*g_payload));
    if (g_payload_fd >= 0) close(g_payload_fd);
    _exit(0);
}

int main(void)
{
    char object_name[64];
    int start_pipe[2];
    pid_t children[2];

    snprintf(object_name, sizeof(object_name), "/timpani_payload_test_%ld",
             (long)getpid());
    shm_unlink(object_name);
    CHECK(pipe(start_pipe) == 0);
    for (int i = 0; i < 2; ++i) {
        children[i] = fork();
        CHECK(children[i] >= 0);
        if (children[i] == 0) {
            close(start_pipe[1]);
            child_publish(object_name, (uint64_t)(i + 1), start_pipe[0]);
        }
    }
    close(start_pipe[0]);
    CHECK(write(start_pipe[1], "xx", 2) == 2);
    close(start_pipe[1]);
    for (int i = 0; i < 2; ++i) {
        int status;
        CHECK(waitpid(children[i], &status, 0) == children[i]);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    configure_payload_test(object_name, 1, ROLE_SUCCESSOR);
    g_options.expected_payload_sources[0] = 1;
    g_options.expected_payload_sources[1] = 2;
    g_options.expected_payload_source_count = 2;
    CHECK(init_payload_object() == 0);
    CHECK(validate_payload(7) == 0);
    __atomic_store_n(&g_payload->slots[payload_slot_index(7, 2)].checksum, 0ULL,
                     __ATOMIC_RELEASE);
    CHECK(validate_payload(7) == -1);

    if (g_payload && g_payload != MAP_FAILED)
        munmap(g_payload, sizeof(*g_payload));
    if (g_payload_fd >= 0) close(g_payload_fd);
    shm_unlink(object_name);
    puts("sample-apps payload protocol tests passed");
    return 0;
}
