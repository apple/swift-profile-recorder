//===----------------------------------------------------------------------===//
//
// This source file is part of the Swift Profile Recorder open source project
//
// Copyright (c) 2021-2024 Apple Inc. and the Swift Profile Recorder project authors
// Licensed under Apache License v2.0
//
// See LICENSE.txt for license information
// See CONTRIBUTORS.txt for the list of Swift Profile Recorder project authors
//
// SPDX-License-Identifier: Apache-2.0
//
//===----------------------------------------------------------------------===//

#define _GNU_SOURCE
#include <stdatomic.h>
#include <signal.h>
#include <stdio.h>
#include <pthread.h>
#include <stdbool.h>
#include <string.h>
#include <limits.h>
#if __has_include(<ptrcheck.h>)
#include <ptrcheck.h>
#else
#define __counted_by(N)
#endif
#include <sys/errno.h>

#include "os_dep.h"
#include "interface.h"
#include "asserts.h"
#include "common.h"

struct collector_to_mutators g_swipr_c2ms = {0};

// Writes `str` as the contents of a JSON string literal, without the enclosing quotes: `"`, `\` and control
// characters are escaped so that thread names and library paths can't break the record they are part of.
static void
swipr_write_json_string_contents(FILE *output, const char *str) {
    for (const unsigned char *c = (const unsigned char *)str; *c != '\0'; c++) {
        if (*c == '"' || *c == '\\') {
            fputc('\\', output);
            fputc(*c, output);
        } else if (*c < 0x20) {
            fprintf(output, "\\u%04x", (unsigned)*c);
        } else {
            fputc(*c, output);
        }
    }
}

static inline void
swipr_state_start_preparing(void) {
    enum swipr_c2ms_state expected = swipr_c2m_idle;
    bool success = atomic_compare_exchange_strong_explicit(&g_swipr_c2ms.c2ms_state,
                                                           &expected,
                                                           swipr_c2m_preparing,
                                                           memory_order_relaxed,
                                                           memory_order_relaxed);
    swipr_precondition(success);
}

static inline void
swipr_state_start_sampling(void) {
    enum swipr_c2ms_state expected = swipr_c2m_preparing;
    bool success = atomic_compare_exchange_strong_explicit(&g_swipr_c2ms.c2ms_state,
                                                           &expected,
                                                           swipr_c2m_sampling,
                                                           memory_order_seq_cst,
                                                           memory_order_seq_cst);
    swipr_precondition(success);
}

static inline void
swipr_state_start_processing(void) {
    enum swipr_c2ms_state expected = swipr_c2m_sampling;
    bool success = atomic_compare_exchange_strong_explicit(&g_swipr_c2ms.c2ms_state,
                                                           &expected,
                                                           swipr_c2m_processing,
                                                           memory_order_acquire,
                                                           memory_order_acquire);
    swipr_precondition(success);
}

static inline void
swipr_state_finish_processing(void) {
    enum swipr_c2ms_state expected = swipr_c2m_processing;
    bool success = atomic_compare_exchange_strong_explicit(&g_swipr_c2ms.c2ms_state,
                                                           &expected,
                                                           swipr_c2m_idle,
                                                           memory_order_relaxed,
                                                           memory_order_relaxed);
    swipr_precondition(success);
}


static inline void
swipr_state_abort_preparing(void) {
    enum swipr_c2ms_state expected = swipr_c2m_preparing;
    bool success = atomic_compare_exchange_strong_explicit(&g_swipr_c2ms.c2ms_state,
                                                           &expected,
                                                           swipr_c2m_idle,
                                                           memory_order_seq_cst,
                                                           memory_order_seq_cst);
    swipr_precondition(success);
}

static int
swipr_dump_shared_objs(FILE *output) {
    size_t all_libs_count = 0;
    struct swipr_dynamic_lib *all_libs = calloc(SWIPR_MAX_LIBS, sizeof(*all_libs));
    if (!all_libs) {
        return 1;
    }
    swipr_os_dep_list_all_dynamic_libs(all_libs, SWIPR_MAX_LIBS, &all_libs_count);

    fprintf(output, "[SWIPR] VERS { \"version\": 1}\n");
    for (size_t i=0; i < all_libs_count; i++) {
        fprintf(output, "[SWIPR] VMAP {\"path\": \"");
        swipr_write_json_string_contents(output, all_libs[i].dl_name);
        fprintf(output,
                "\", "
                "\"architecture\": \"%s\", "
                "\"segmentSlide\": \"0x%lx\", "
                "\"segmentStartAddress\": \"0x%lx\", "
                "\"segmentEndAddress\": \"0x%lx\""
                "}\n",
                all_libs[i].dl_arch, all_libs[i].dl_seg_slide,
                all_libs[i].dl_seg_start_addr, all_libs[i].dl_seg_end_addr);
    }
    UNSAFE_DEBUG("Number of libraries mapped: %zu \n", all_libs_count);
    free(all_libs);
    return 0;
}

static int
swipr_initialise_c2ms(FILE *output) {
    for (int i=0; i<SWIPR_MAX_MUTATOR_THREADS; i++) {
        g_swipr_c2ms.c2ms_c2ms[i].c2m_thread_id = 0;
        g_swipr_c2ms.c2ms_c2ms[i].c2m_proceed = NULL;
        g_swipr_c2ms.c2ms_c2ms[i].m2c_proceed = NULL;
    }

    return swipr_dump_shared_objs(output);
}

void
swipr_sampler_unwind_thread(int i,
                            struct swipr_minidump *minidump,
                            const char *thread_name,
                            enum swipr_thread_state thread_state,
                            struct timespec time) {
    // Static: the cursor holds a 16k stack copy and only one sampler runs at a time; init sets all but the copy.
    static struct swipr_fp_unwinder_cursor cursor;
    swipr_fp_unwinder_init(&cursor, &g_swipr_c2ms.c2ms_c2ms[i].c2m_tiny_context);
    UNSAFE_DEBUG("[%d: %lu] starting unwind\n",
                 i,
                 (uintptr_t)g_swipr_c2ms.c2ms_c2ms[i].c2m_thread_id);

    int ret = -1;
    size_t next_stack_frame_idx = 0;
    while (next_stack_frame_idx < SWIPR_MAX_STACK_DEPTH && (ret = swipr_fp_unwinder_step(&cursor)) > 0) {
        struct swipr_stackframe *stack_frame = &minidump->md_stack[next_stack_frame_idx++];
        swipr_fp_unwinder_get_reg(&cursor, SWIPR_FP_UNWINDER_REG_IP, &stack_frame->sf_ip);
        swipr_fp_unwinder_get_reg(&cursor, SWIPR_FP_UNWINDER_REG_FP, &stack_frame->sf_sp);
        UNSAFE_DEBUG("[%d: %lu] ip=%lx, sp=%lx, ret=%d\n",
                     i,
                     (uintptr_t)g_swipr_c2ms.c2ms_c2ms[i].c2m_thread_id,
                     stack_frame->sf_ip,
                     stack_frame->sf_sp,
                     ret);
    }

    UNSAFE_DEBUG("[%d: %lu] unwind done, ret=%d\n",
                 i,
                 (uintptr_t)g_swipr_c2ms.c2ms_c2ms[i].c2m_thread_id,
                 ret);
    minidump->md_stack_depth = next_stack_frame_idx;
    minidump->md_time = time;
    minidump->md_pid = getpid();
    minidump->md_tid = g_swipr_c2ms.c2ms_c2ms[i].c2m_thread_id;
    strcpy(minidump->md_thread_name, thread_name);
    minidump->md_thread_state = thread_state;
}

static int
swipr_make_sample(struct swipr_minidump *minidumps,
                 size_t minidumps_capacity,
                 size_t *minidumps_count_ptr,
                 enum swipr_sampling_mode mode) {
    swipr_state_start_preparing();

    size_t num_threads = 0;
    int err;
    struct thread_info *all_threads = swipr_os_dep_create_thread_list(&num_threads, mode);
    if (all_threads == NULL) {
        swipr_state_abort_preparing();
        return 1;
    }
    
    *minidumps_count_ptr = num_threads;
    UNSAFE_DEBUG("sampling %lu threads (controller is %lu)\n", num_threads, (uintptr_t)swipr_os_dep_get_thread_id());
    
    err = swipr_os_dep_sample_prepare(num_threads, all_threads, minidumps);
    if (err != 0) {
        swipr_os_dep_destroy_thread_list(all_threads);
        swipr_state_abort_preparing();
        return 1;
    }

    swipr_state_start_sampling();
    struct timespec start_time = swipr_sampler_get_current_time();
    swipr_os_dep_sample_threads(num_threads, all_threads, minidumps, start_time, mode);
    
    swipr_state_start_processing();
    swipr_state_finish_processing();
    
    err = swipr_os_dep_sample_cleanup(num_threads, all_threads);
    return err;
}

#define SWIPR_STACK_JSON_PRE_IP "[SWIPR] STCK {\"ip\": \"0x"
#define SWIPR_STACK_JSON_PRE_SP "\", \"sp\": \"0x"
#define SWIPR_STACK_JSON_END "\"}\n"
// `"" s` rejects a pointer variable, so `sizeof` is the literal's size.
#define SWIPR_LIT_LENGTH_WITHOUT_NUL(s) (sizeof("" s) - 1)
#define SWIPR_HEX_MAX (2 * sizeof(uintptr_t))
enum {
    SWIPR_STACK_JSON_MAX = SWIPR_LIT_LENGTH_WITHOUT_NUL(SWIPR_STACK_JSON_PRE_IP)
        + SWIPR_LIT_LENGTH_WITHOUT_NUL(SWIPR_STACK_JSON_PRE_SP)
        + SWIPR_LIT_LENGTH_WITHOUT_NUL(SWIPR_STACK_JSON_END)
        + 2 * SWIPR_HEX_MAX
};
_Static_assert(sizeof(uintptr_t) != 8 || SWIPR_STACK_JSON_MAX == 70, "unexpected stack line size");
_Static_assert(sizeof(uintptr_t) == sizeof(unsigned long), "__builtin_clzl must count uintptr_t bits");
// Each fwrite stays within PIPE_BUF and ends at a line end, so on unbuffered stderr each write(2) of lines is atomic on a pipe.
#define SWIPR_STACK_BUF_SIZE PIPE_BUF
_Static_assert(SWIPR_STACK_BUF_SIZE >= SWIPR_STACK_JSON_MAX, "a stack line must fit in one write");

#define SWIPR_PUT_LITERAL(out, len, s) \
    (memcpy((out) + (len), (s), SWIPR_LIT_LENGTH_WITHOUT_NUL(s)), (len) += SWIPR_LIT_LENGTH_WITHOUT_NUL(s))

// Same digits as printf's %lx. Returns: the number of chars written.
static size_t
swipr_put_hex(char *__counted_by(SWIPR_HEX_MAX) out, uintptr_t value) {
    size_t n = (8 * sizeof(value) - __builtin_clzl(value | 1) + 3) / 4;
    for (size_t i = n; i > 0; i--) {
        out[i - 1] = "0123456789abcdef"[value & 0xf];
        value >>= 4;
    }
    return n;
}

// Every piece has a compile-time maximum; a new piece must be added to SWIPR_STACK_JSON_MAX. Writes no NUL.
static size_t
swipr_write_stack_json(char *__counted_by(SWIPR_STACK_JSON_MAX) out, uintptr_t ip, uintptr_t sp) {
    size_t len = 0;
    SWIPR_PUT_LITERAL(out, len, SWIPR_STACK_JSON_PRE_IP);
    len += swipr_put_hex(out + len, ip);
    SWIPR_PUT_LITERAL(out, len, SWIPR_STACK_JSON_PRE_SP);
    len += swipr_put_hex(out + len, sp);
    SWIPR_PUT_LITERAL(out, len, SWIPR_STACK_JSON_END);
    return len;
}

// printf's formatter dominated the sampler's time with deep stacks on macOS, so the hex is written by hand.
static void
swipr_write_stack(FILE *output, const struct swipr_minidump *minidump, char *__counted_by(buf_size) buf, size_t buf_size) {
    swipr_precondition(buf_size >= SWIPR_STACK_JSON_MAX);
    size_t pos = 0;
    for (size_t s=0; s<minidump->md_stack_depth; s++) {
        if (buf_size - pos < SWIPR_STACK_JSON_MAX) {
            fwrite(buf, 1, pos, output);
            pos = 0;
        }
        size_t len = swipr_write_stack_json(buf + pos, minidump->md_stack[s].sf_ip, minidump->md_stack[s].sf_sp);
        swipr_precondition(len <= SWIPR_STACK_JSON_MAX);
        pos += len;
    }
    fwrite(buf, 1, pos, output);
}

int
swipr_request_sample(FILE *output,
                     size_t sample_count,
                     useconds_t usecs_between_samples,
                     enum swipr_sampling_mode mode) {
    size_t num_minidumps = 0;
    char old_thread_name[128] = {0};
    swipr_os_dep_get_current_thread_name(old_thread_name, sizeof(old_thread_name));
    struct timespec current_time = swipr_sampler_get_current_time();
    struct swipr_minidump *minidumps = NULL;
    char *stack_buf = NULL;

#if !defined(__linux__) && !defined(__APPLE__)
    fprintf(output,
            "[SWIPR] MESG { \"message\": \"Unsupported OS, cannot generate samples yet.\", \"exit\": 1 }\n");
    return 1;
#endif

    minidumps = calloc(SWIPR_MAX_MUTATOR_THREADS, sizeof(*minidumps));
    stack_buf = malloc(SWIPR_STACK_BUF_SIZE);
    if (!minidumps || !stack_buf) {
        free(minidumps);
        free(stack_buf);
        fprintf(output,
                "[SWIPR] MESG { \"message\": \"ProfileRecorder could not allocate memory for sampling.\", \"exit\": 1 }\n");
        return 1;
    }

    int err = swipr_initialise_c2ms(output);
    if (err) {
        fprintf(output,
                "[SWIPR] MESG { \"message\": \"ProfileRecorder initialisation failed, error: %d.\" }\n",
                err);
        free(minidumps);
        minidumps = NULL;
        free(stack_buf);
        return err;
    }

    fprintf(output,
            "[SWIPR] CONF { "
            "\"sampleCount\": %llu, "
            "\"microSecondsBetweenSamples\": %llu, "
            "\"currentTimeSeconds\": %llu, "
            "\"currentTimeNanoseconds\": %llu, "
            "\"mode\": \"%s\", "
            "}\n",
            (unsigned long long)sample_count,
            (unsigned long long)usecs_between_samples,
            (unsigned long long)current_time.tv_sec,
            (unsigned long long)current_time.tv_nsec,
            mode == SWIPR_SAMPLING_CPU ? "cpu" : "wall");

    swipr_os_dep_set_current_thread_name("swipr-sampling");
    for (size_t sample_no=0; sample_no<sample_count; sample_no++) {
        err = swipr_make_sample(minidumps, SWIPR_MAX_MUTATOR_THREADS, &num_minidumps, mode);
        if (err) {
            fprintf(output,
                    "[SWIPR] MESG { \"message\": \"Sample %lu failed, error: %d.\" }\n",
                    sample_no, err);
            continue;
        }

        for (size_t t=0; t<num_minidumps; t++) {
            struct swipr_minidump *minidump = &minidumps[t];
            if (minidump->md_tid == 0) {
                continue; // not sampled this tick
            }
            fprintf(output,
                    "[SWIPR] SMPL {"
                    "\"pid\": %d, "
                    "\"tid\": %lu, "
                    "\"name\": \"",
                    minidump->md_pid,
                    (uintptr_t)minidump->md_tid);
            swipr_write_json_string_contents(output, minidump->md_thread_name);
            fprintf(output,
                    "\", "
                    "\"timeSec\": %ld, "
                    "\"timeNSec\": %ld, "
                    "\"state\": \"%s\""
                    "}\n",
                    minidump->md_time.tv_sec,
                    minidump->md_time.tv_nsec,
                    swipr_thread_state_name(minidump->md_thread_state)
                    );

            swipr_write_stack(output, minidump, stack_buf, SWIPR_STACK_BUF_SIZE);

            fprintf(output, "[SWIPR] DONE\n");
        }
        UNSAFE_DEBUG("done sample %lu\n", sample_no);
        fflush(output);
        usleep(usecs_between_samples);
    }
    swipr_os_dep_set_current_thread_name(old_thread_name);

    free(minidumps);
    minidumps = NULL;
    free(stack_buf);
    return 0;
}

static void
profiling_handler(int signo, siginfo_t *info, void *ucontext_untyped)
{
    enum swipr_c2ms_state state = atomic_load_explicit(&g_swipr_c2ms.c2ms_state, memory_order_acquire);
    swipr_precondition(state == swipr_c2m_sampling);

    int my_idx = -1;
    const swipr_os_dep_thread_id my_thread_id = swipr_os_dep_get_thread_id();

    UNSAFE_DEBUG("thread %lu: collecting context\n", (uintptr_t)my_thread_id);
    for (int i=0; i<SWIPR_MAX_MUTATOR_THREADS; i++) {
        if (g_swipr_c2ms.c2ms_c2ms[i].c2m_thread_id == my_thread_id) {
            my_idx = i;
            break;
        }
    }
    swipr_precondition(my_idx >= 0);
    ucontext_t *uc = (ucontext_t *)ucontext_untyped;
    int err = swipr_fp_unwinder_getcontext(&g_swipr_c2ms.c2ms_c2ms[my_idx].c2m_tiny_context, uc);
    
    swipr_precondition(err == 0);
    UNSAFE_DEBUG("thread %lu: done collecting context\n", (uintptr_t)my_thread_id);

    swipr_os_dep_sem_signal(g_swipr_c2ms.c2ms_c2ms[my_idx].m2c_proceed);
    UNSAFE_DEBUG("thread %lu: waiting for collector\n", (uintptr_t)my_thread_id);
    swipr_os_dep_sem_wait(g_swipr_c2ms.c2ms_c2ms[my_idx].c2m_proceed);
    UNSAFE_DEBUG("thread %lu: continuing execution\n", (uintptr_t)my_thread_id);
    swipr_os_dep_sem_signal(g_swipr_c2ms.c2ms_c2ms[my_idx].m2c_proceed);
}

int swipr_initialize(void) {
    struct sigaction act = { 0 };

    act.sa_flags = SA_NODEFER | SA_SIGINFO;
    act.sa_sigaction = &profiling_handler;
    int err = sigaction(SIGPROF, &act, NULL);
    swipr_precondition(err == 0);

    return 0;
}
