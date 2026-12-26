/*
 * Copyright (c) 2025 Nikita Ukhrenkov <thekit@disroot.org>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 */

#ifndef TLS_PATCHER_H
#define TLS_PATCHER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*hybris_tls_patcher_t)(void* segment_addr, size_t segment_size, const char* library_name);
typedef void (*hybris_register_thunk_region_t)(void* start, size_t size);
typedef size_t (*hybris_count_tls_t)(void* segment_addr, size_t segment_size);
/* Record a promoted TLS module and copy its .tdata into the calling
 * thread's bionic static-TLS area. The linker calls this from
 * promote_tls_module_to_static() so the registering thread sees the
 * correct initial values for `__thread` variables in the dlopened
 * bionic .so. Hooks owns the .tdata copy thereafter; other threads
 * replay the registry on first hooked-libc call. `segment_size` is
 * memsz: filesz (`init_size`) bytes get memcpy'd, the trailing
 * `segment_size - init_size` bytes are .tbss zeros that the static-TLS
 * area already provides — but the bounds check covers all of memsz so a
 * future segment that overruns BIONIC_STATIC_TLS_SIZE aborts loudly. */
typedef void (*hybris_init_static_tls_for_thread_t)(size_t static_offset,
                                                    const void* init_ptr,
                                                    size_t init_size,
                                                    size_t segment_size);

#define HYBRIS_CODE_SEGMENTS 4

/* A library that is mapped, but not patched or relocated yet, for
 * patch_cache.c. */
struct hybris_code {
    const void* id; /* its GNU build ID */
    size_t id_size;
    uint64_t file_size;
    char* start;
    size_t elf_size; /* the thunks come after that */
    size_t room;     /* reserved for them */
    size_t segments;
    struct {
        void* addr;
        size_t size;
        int prot; /* once it is patched */
    } segment[HYBRIS_CODE_SEGMENTS];
};
/* Map the patched code an earlier program stored. 1: the library is ready,
 * 0: nothing done, it has to be patched, -1: it can't be loaded. */
typedef int (*hybris_load_patched_t)(const struct hybris_code* code);
/* Store it, after patching with that many thunks. */
typedef void (*hybris_store_patched_t)(const struct hybris_code* code, size_t thunks);

/* Function pointers passed from hooks.c to the Android linker */
struct hybris_tls_patcher_funcs {
    hybris_tls_patcher_t patch_tls;
    hybris_register_thunk_region_t register_thunk_region;
    hybris_count_tls_t count_tls;
    hybris_init_static_tls_for_thread_t init_static_tls_for_thread;
    hybris_load_patched_t load_patched;
    hybris_store_patched_t store_patched;
};
typedef struct hybris_tls_patcher_funcs hybris_tls_patcher_funcs_t;

/* Register a thunk region for the current library being patched */
void hybris_register_thunk_region(void* start, size_t size);

/* Count MRS TPIDR_EL0 instructions in a code segment */
size_t hybris_count_tls(void* segment_addr, size_t segment_size);

/* Patch TLS accesses in the given segment at runtime */
void hybris_patch_tls(void* segment_addr, size_t segment_size, const char* library_name);

/* Patched places in the order of their thunks: the segment in the upper two
 * bits, then the instruction in it, and the register in the lower five. */
int hybris_tls_sites(const struct hybris_code* code, const void* thunks, size_t count, uint32_t* sites);
/* Write the thunks for them. */
void hybris_write_thunks(const struct hybris_code* code, const uint32_t* sites, size_t count, void* thunks);
/* Whether `patched` is `code`, but for the patched places. */
int hybris_same_code(const uint32_t* patched, const void* code, size_t count);

int hybris_load_patched(const struct hybris_code* code);
void hybris_store_patched(const struct hybris_code* code, size_t thunks);

#ifdef __cplusplus
}
#endif

#endif /* TLS_PATCHER_H */
