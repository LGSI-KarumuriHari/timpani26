// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "timpani_data_shm.h"
#include "timpani_data_shm_proto.h"
#include "timpani_evt_shm.h"
#include "ttsched_shm.h"

#ifndef TIMPANI_EVT_SHM_PATH
#define TIMPANI_EVT_SHM_PATH "/timpani_evt"
#endif

static inline int timpani_task_has_event_binding(const char* name)
{
    struct stat status;
    struct timpani_evt_shm* shm;
    int found = 0;
    int fd;
    uint32_t i;

    if (!name || name[0] == '\0') return 0;
    fd = shm_open(TIMPANI_EVT_SHM_PATH, O_RDONLY, 0);
    if (fd < 0) return 0;
    if (fstat(fd, &status) != 0 ||
        status.st_size != (off_t)sizeof(struct timpani_evt_shm)) {
        close(fd);
        return 0;
    }
    shm = mmap(NULL, sizeof(*shm), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (shm == MAP_FAILED) return 0;
    if (timpani_evt_shm_header_ok(shm)) {
        for (i = 0; i < TIMPANI_EVT_SLOTS; ++i) {
            if (timpani_evt_ld32(&shm->slots[i].active) != 0U &&
                timpani_evt_shm_name_is(&shm->slots[i], name)) {
                found = 1;
                break;
            }
        }
    }
    munmap(shm, sizeof(*shm));
    return found;
}

static inline int timpani_task_has_data_binding(const char* name)
{
    volatile struct timpani_ttsched_shm* tt;
    volatile struct timpani_data_shm* data;
    struct ttsched_snapshot snap;
    struct stat tt_status;
    struct stat data_status;
    uint64_t data_gen;
    uint64_t instance;
    int found = 0;
    int tt_fd;
    int data_fd;

    if (!name || name[0] == '\0') return 0;
    tt_fd = shm_open(TIMPANI_TTSCHED_SHM_NAME, O_RDONLY, 0);
    if (tt_fd < 0) return 0;
    if (fstat(tt_fd, &tt_status) != 0 ||
        tt_status.st_size != (off_t)sizeof(struct timpani_ttsched_shm)) {
        close(tt_fd);
        return 0;
    }
    tt = mmap(NULL, sizeof(*tt), PROT_READ, MAP_SHARED, tt_fd, 0);
    close(tt_fd);
    if (tt == MAP_FAILED) return 0;
    data_fd = shm_open(TIMPANI_DATA_NAME, O_RDONLY, 0);
    if (data_fd < 0) {
        munmap((void*)tt, sizeof(*tt));
        return 0;
    }
    if (fstat(data_fd, &data_status) != 0 ||
        data_status.st_size != (off_t)sizeof(struct timpani_data_shm)) {
        close(data_fd);
        munmap((void*)tt, sizeof(*tt));
        return 0;
    }
    data = mmap(NULL, sizeof(*data), PROT_READ, MAP_SHARED, data_fd, 0);
    close(data_fd);
    if (data == MAP_FAILED) {
        munmap((void*)tt, sizeof(*tt));
        return 0;
    }
    if (ttsched_shm_read(tt, name, &snap) && snap.valid && snap.idx >= 0 &&
        timpani_data_ld32(&data->header.magic) == TIMPANI_DATA_MAGIC &&
        __atomic_load_n(&data->header.abi_version, __ATOMIC_ACQUIRE) ==
            TIMPANI_DATA_ABI_VERSION &&
        timpani_data_ld32(&data->header.abi_size) == sizeof(*data)) {
        data_gen = timpani_data_ld64(&data->header.publication_generation);
        instance = timpani_data_ld64(&data->header.instance_id);
        found =
            data_gen != 0ULL && (data_gen & 1ULL) == 0ULL && instance != 0ULL &&
            snap.generation != 0U &&
            timpani_data_ld64(&data->header.schedule_generation) ==
                (uint64_t)snap.generation &&
            (uint32_t)snap.idx < __atomic_load_n(&data->header.n_pipeline_tasks,
                                                 __ATOMIC_ACQUIRE);
    }
    munmap((void*)data, sizeof(*data));
    munmap((void*)tt, sizeof(*tt));
    return found;
}
