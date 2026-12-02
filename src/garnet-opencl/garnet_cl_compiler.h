#ifndef GARNET_CL_COMPILER_H
#define GARNET_CL_COMPILER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "garnet_cl_types.h"

/* Optional external OpenCL-C to SPIR-V compiler hook (clspv) with strict option sanitization. */

bool garnet_cl_compiler_available(char *path_out, size_t path_cap);

/* Validates OpenCL C build options strictly without invoking any shell. */
bool garnet_cl_validate_build_options(const char *options);

/* Compiles OpenCL C source to SPIR-V via execv(clspv). Returns CL_SUCCESS,
 * CL_COMPILER_NOT_AVAILABLE, CL_INVALID_BUILD_OPTIONS, or CL_BUILD_PROGRAM_FAILURE. */
cl_int garnet_cl_compile_opencl_c(const char *source, size_t source_len, const char *options, uint8_t **spirv_out,
                                  size_t *spirv_len_out, char *log_out, size_t log_cap);

#endif /* GARNET_CL_COMPILER_H */
