/*
 * NXSljit.h - Nintendo Switch backend configuration for SLJIT (cppia JIT).
 *
 * libhxcpp compiles SLJIT by textually including sljitLir.c from
 * CppiaCompiler.cpp, and its built-in executable allocators use mmap()
 * (sys/mman.h), which devkitA64 does not provide.
 *
 * Instead of patching libhxcpp, this header switches SLJIT to the
 * "user provided allocator" mode:
 *
 *   - SLJIT_EXECUTABLE_ALLOCATOR = 0: do not include any allocator_src file.
 *   - SLJIT_UTIL_STACK = 0: the stack helper also needs mmap.
 *   - SLJIT_PROT_EXECUTABLE_ALLOCATOR = 1: keep SLJIT's split RW/RX pointer
 *     arithmetic (SLJIT_ADD_EXEC_OFFSET). The code generator writes to the
 *     writable alias and returns the executable alias plus an offset.
 *   - SLJIT_MALLOC_EXEC / SLJIT_FREE_EXEC / SLJIT_EXEC_OFFSET: point to the
 *     libnx allocator implemented in NXSljitAllocator.cpp.
 *
 * The header is force-included only into the "cppia" build group (see
 * xml/nx-files.xml), which is the only group that compiles sljitLir.c.
 * Projects that do not want the JIT should use -D CPPIA_NO_JIT, which stops
 * CppiaCompiler.cpp (and therefore SLJIT) from being compiled at all.
 */
#ifndef HXCPP_NX_SLJIT_H
#define HXCPP_NX_SLJIT_H

#if defined(__SWITCH__) || defined(HX_NX)

#ifndef SLJIT_UTIL_STACK
#define SLJIT_UTIL_STACK 0
#endif

#ifndef SLJIT_EXECUTABLE_ALLOCATOR
#define SLJIT_EXECUTABLE_ALLOCATOR 0
#endif

/* Inform SLJIT that generated code has a different address than the buffer it
   was written to. sljitLir.c uses this to define SLJIT_ADD_EXEC_OFFSET. */
#ifndef SLJIT_PROT_EXECUTABLE_ALLOCATOR
#define SLJIT_PROT_EXECUTABLE_ALLOCATOR 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Types match sljit_uw/sljit_sw on a 64-bit Switch build (unsigned long/long).
   They are declared with the C width types here because SLJIT's own headers
   are included after this file. */
void *sljit_malloc_exec(unsigned long size);
void sljit_free_exec(void *ptr);
void nx_sljit_free_exec(void *ptr);
long sljit_exec_offset(void *code);
void sljit_free_unused_memory_exec(void);

#ifdef __cplusplus
}
#endif

#ifndef SLJIT_MALLOC_EXEC
#define SLJIT_MALLOC_EXEC(size, exec_allocator_data) sljit_malloc_exec((unsigned long)(size))
#endif

/* libhxcpp's allocator probe in CppiaCompiler::canRun() frees the pointer
   returned by SLJIT_MALLOC_EXEC (the writable alias), while sljit_free_exec()
   expects the executable alias used by the code generator.  Route both through
   nx_sljit_free_exec(), which translates RW -> RX when needed. */
#ifndef SLJIT_FREE_EXEC
#define SLJIT_FREE_EXEC(ptr, exec_allocator_data) nx_sljit_free_exec((void *)(ptr))
#endif

#ifndef SLJIT_EXEC_OFFSET
#define SLJIT_EXEC_OFFSET(code) sljit_exec_offset((void *)(code))
#endif

#endif /* __SWITCH__ / HX_NX */

#endif /* HXCPP_NX_SLJIT_H */
