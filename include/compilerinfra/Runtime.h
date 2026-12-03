#pragma once
#include <stddef.h>
#include <stdint.h>
#if defined(__GNUC__)
#pragma GCC visibility push(default)
#endif
#ifdef __cplusplus
extern "C" {
#endif
typedef struct ci_compiler ci_compiler;
typedef struct {
  void *data;
  size_t size;
} ci_buffer;
// ABI v1. Each non-null error string and each returned buffer belongs to the
// caller and must be released with ci_free in the same library.
uint32_t ci_abi_version(void);
const char *ci_open(const char *configuration_json, ci_compiler **out);
const char *ci_derive(const ci_compiler *, const char *configuration_json,
                      ci_compiler **out);
const char *ci_describe(const ci_compiler *, ci_buffer *json);
const char *ci_doctor(const ci_compiler *, ci_buffer *json);
const char *ci_compile(const ci_compiler *, const char *exit_name,
                       const void *input, size_t size, const char *after,
                       const char *through, int assembly_text,
                       ci_buffer *output, ci_buffer *events_json);
// Unobserved compilation returns its ID separately from the artifact.
const char *ci_compile_plain(const ci_compiler *, const char *exit_name,
                             const void *input, size_t size, const char *after,
                             const char *through, int assembly_text,
                             ci_buffer *output, ci_buffer *id);
const char *ci_compile_runtime(const ci_compiler *, const char *exit_name,
                               const void *input, size_t size, ci_buffer *artifact,
                               ci_buffer *receipt);
const char *ci_compile_measured(const ci_compiler *, const char *exit_name,
                                const void *input, size_t size, ci_buffer *artifact,
                                ci_buffer *report);
// Resume at a verified boundary and package the final artifact and its trace.
const char *ci_compile_replay(const ci_compiler *, const char *exit_name,
                              const char *after, const void *input, size_t size,
                              const char *root_sha256, ci_buffer *output,
                              ci_buffer *report);
// Returns a compilation ID, input identity and executed transformation events.
// An external checkpoint may supply its original root SHA-256. With no known
// unique origin, the checkpoint itself is the root.
const char *ci_compile_trace(const ci_compiler *, const char *exit_name,
                             const void *input, size_t size, const char *after,
                             const char *through, int assembly_text,
                             const char *root_sha256, ci_buffer *output,
                             ci_buffer *report);
void ci_close(ci_compiler *);
void ci_free(const void *);
#if defined(__GNUC__)
#pragma GCC visibility pop
#endif
#ifdef __cplusplus
}
#endif
