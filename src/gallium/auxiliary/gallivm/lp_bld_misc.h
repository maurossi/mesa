/**************************************************************************
 *
 * Copyright 2012 VMware, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
 * IN NO EVENT SHALL VMWARE AND/OR ITS SUPPLIERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 **************************************************************************/


#ifndef LP_BLD_MISC_H
#define LP_BLD_MISC_H

#include <stdbool.h>

#include <llvm/Config/llvm-config.h>
#include <llvm-c/ExecutionEngine.h>
#include <llvm-c/Target.h>

#include "util/detect_os.h"

#if DETECT_OS_APPLE
#include <TargetConditionals.h>
#endif

/* Under the hardened runtime, macOS runs JIT code only from MAP_JIT memory. */
#if DETECT_OS_APPLE && TARGET_OS_OSX
#define LP_USE_MAP_JIT 1
#else
#define LP_USE_MAP_JIT 0
#endif


#ifdef __cplusplus
extern "C" {
#endif

/*
 * some shaders use function pointers incorrectly so can't be relinked
 * properly. (mostly the fallback fetch shaders).
 * We should fix them, but the dont_cache flag can be set for now,
 * so they don't end up getting cached at all.
 */
struct lp_cached_code {
   void *data;
   size_t data_size;
   bool dont_cache;
   void *jit_obj_cache;
};

struct lp_generated_code;

extern LLVMTargetLibraryInfoRef
gallivm_create_target_library_info(const char *triple);

extern void
gallivm_dispose_target_library_info(LLVMTargetLibraryInfoRef library_info);

extern void
lp_set_target_options(void);

extern void
lp_bld_init_native_targets();

extern int
lp_build_create_jit_compiler_for_module(LLVMExecutionEngineRef *OutJIT,
                                        struct lp_generated_code **OutCode,
                                        struct lp_cached_code *cache_out,
                                        LLVMModuleRef M,
                                        LLVMMCJITMemoryManagerRef MM,
                                        unsigned OptLevel,
                                        char **OutError);

extern void
lp_free_generated_code(struct lp_generated_code *code);

extern LLVMMCJITMemoryManagerRef
lp_get_default_memory_manager();

extern void
lp_free_memory_manager(LLVMMCJITMemoryManagerRef memorymgr);

extern LLVMValueRef
lp_get_called_value(LLVMValueRef call);

extern bool
lp_is_function(LLVMValueRef v);

void
lp_free_objcache(void *objcache);

void
lp_set_module_stack_alignment_override(LLVMModuleRef M, unsigned align);
#ifdef __cplusplus

void
lp_build_fill_mattrs(std::vector<std::string> &MAttrs);

void
lp_build_dump_mattrs(std::vector<std::string> &MAttrs);

}

#if LP_USE_MAP_JIT
#include <pthread.h>

/*
 * Write access to MAP_JIT memory for one link.  On arm64, each thread sees
 * MAP_JIT pages as writable or as executable, never both.  The linker must
 * write the code, and end the window, on the thread that began it.  Windows
 * nest on one thread.
 */
class LPJITWriteWindow {
   bool Writing = false;
   pthread_t Writer;

   void checkWriter();

   public:
      LPJITWriteWindow() = default;
      LPJITWriteWindow(const LPJITWriteWindow &) = delete;
      LPJITWriteWindow &operator=(const LPJITWriteWindow &) = delete;

      void begin();
      void end();
};
#endif
#endif


#endif /* !LP_BLD_MISC_H */
