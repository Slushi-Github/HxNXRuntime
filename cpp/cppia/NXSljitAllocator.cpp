/*
 * NXSljitAllocator.cpp - libnx JIT backend for SLJIT (cppia JIT).
 *
 * SLJIT is configured by NXSljit.h to use an externally provided executable
 * allocator. This file implements that allocator with libnx's JIT API:
 *
 *   jitCreate()                reserves the buffer and returns the writable
 *                              and executable aliases (rx_addr/rw_addr).
 *   jitTransitionToExecutable() maps the executable alias and, depending on
 *                              the JIT type, flushes/invalidates the caches.
 *   jitClose()                 releases both aliases.
 *
 * SLJIT's own chunk allocator (sljitExecAllocatorCore.c) is reused unchanged:
 * it only needs alloc_chunk/free_chunk plus the allocator lock. The chunk
 * header stores the executable alias so SLJIT can compute the RW -> RX offset.
 *
 * The executable alias must exist before code generation finishes, because
 * SLJIT flushes/invalidates the cache on the executable address range. It is
 * therefore mapped in alloc_chunk(), right after jitCreate().
 *
 * The Jit object is kept in a heap node, never inside the chunk mapping:
 * jitClose() unmaps the RW alias before reading the remaining fields (and, for
 * the SetProcessMemoryPermission type, it also frees the source buffer). A Jit
 * stored in the chunk would therefore fault during close.
 */
#include "NXSljit.h"

#if defined(__SWITCH__) || defined(HX_NX)

#include <switch.h>
#include <pthread.h>
#include <stdlib.h>

/* Pulls in the SLJIT types, macros and assertions. NXSljit.h must be included
   first so the configuration macros are already defined. */
#include <cppia/sljit_src/sljitLir.h>

/* Defined by sljitLir.c for the translation unit that includes it. On ARM64
   code pointers are direct (no SLJIT_INDIRECT_CALL). */
#ifndef SLJIT_CODE_TO_PTR
#define SLJIT_CODE_TO_PTR(code) ((void *)(code))
#endif

/* sljitUtils.c only defines the allocator lock when SLJIT_EXECUTABLE_ALLOCATOR
   is enabled, and this backend turns it off. The chunk allocator is still
   shared between threads, so it keeps its own lock. */
static pthread_mutex_t nx_sljit_allocator_lock = PTHREAD_MUTEX_INITIALIZER;
#define SLJIT_ALLOCATOR_LOCK() pthread_mutex_lock(&nx_sljit_allocator_lock)
#define SLJIT_ALLOCATOR_UNLOCK() pthread_mutex_unlock(&nx_sljit_allocator_lock)

/* Live chunks: keeps the Jit handle and both aliases outside the chunk mapping
   so nx_sljit_free_exec() can translate RW -> RX and free_chunk() can close the
   JIT safely. */
struct nx_sljit_chunk
{
   Jit jit;
   void *rw;
   void *rx;
   sljit_uw size;
   struct nx_sljit_chunk *next;
};

static struct nx_sljit_chunk *nx_sljit_chunks = NULL;

/* sljitExecAllocatorCore.c expects this header at the start of each chunk.
   Only the executable alias is needed there; the rest lives in the node. */
struct sljit_chunk_header
{
   void *executable;
   struct nx_sljit_chunk *node;
};

/* hbloader recycles the process when the .nro returns to hbmenu, so every
   executable chunk must be released before exit: the CodeMemory handles and
   the RX mappings otherwise survive into the next program and crash it. */
static void nx_sljit_close_all(void)
{
   SLJIT_ALLOCATOR_LOCK();
   struct nx_sljit_chunk *node = nx_sljit_chunks;
   nx_sljit_chunks = NULL;
   SLJIT_ALLOCATOR_UNLOCK();

   while (node != NULL)
   {
      struct nx_sljit_chunk *next = node->next;
      jitClose(&node->jit);
      free(node);
      node = next;
   }
}

#define SLJIT_HAS_CHUNK_HEADER
#define SLJIT_HAS_EXECUTABLE_OFFSET

static SLJIT_INLINE struct sljit_chunk_header *alloc_chunk(sljit_uw size)
{
   Jit jit;

   if (R_FAILED(jitCreate(&jit, (size_t)size)))
      return NULL;

   /* Map the RX alias now: SLJIT flushes the instruction cache through the
      executable address when code generation finishes. */
   if (R_FAILED(jitTransitionToExecutable(&jit)))
   {
      jitClose(&jit);
      return NULL;
   }

   struct nx_sljit_chunk *node = (struct nx_sljit_chunk *)malloc(sizeof(*node));
   if (node == NULL)
   {
      jitClose(&jit);
      return NULL;
   }

   node->jit = jit;
   node->rw = jitGetRwAddr(&node->jit);
   node->rx = jitGetRxAddr(&node->jit);
   node->size = (sljit_uw)node->jit.size;
   node->next = nx_sljit_chunks;
   nx_sljit_chunks = node;

   struct sljit_chunk_header *chunk = (struct sljit_chunk_header *)node->rw;
   chunk->executable = node->rx;
   chunk->node = node;

   static bool s_atexit_registered = false;
   if (!s_atexit_registered)
   {
      s_atexit_registered = true;
      atexit(nx_sljit_close_all);
   }

   return chunk;
}

static SLJIT_INLINE void free_chunk(void *chunk, sljit_uw size)
{
   SLJIT_UNUSED_ARG(size);

   struct sljit_chunk_header *header = ((struct sljit_chunk_header *)chunk) - 1;
   struct nx_sljit_chunk *node = header->node;

   struct nx_sljit_chunk **link = &nx_sljit_chunks;
   while (*link != NULL && *link != node)
      link = &(*link)->next;
   if (*link == node)
      *link = node->next;

   /* jitClose() unmaps the chunk, so the header must not be touched after. */
   jitClose(&node->jit);
   free(node);
}

/* Rename the core allocator's free function so we can wrap it: the code
   generator returns RX pointers, but libhxcpp's canRun() probe frees the RW
   pointer from SLJIT_MALLOC_EXEC directly. The wrapper accepts both. */
#define sljit_free_exec nx_sljit_free_exec_core
#include <cppia/sljit_src/allocator_src/sljitExecAllocatorCore.c>
#undef sljit_free_exec

/* Translate an RW alias pointer to its RX alias. Pointers already in the RX
   range (the normal case for generated code) are left untouched. */
static void *nx_sljit_to_rx(void *ptr)
{
   if (ptr == NULL)
      return NULL;

   SLJIT_ALLOCATOR_LOCK();
   struct nx_sljit_chunk *node = nx_sljit_chunks;
   for (; node != NULL; node = node->next)
   {
      sljit_uw rw = (sljit_uw)node->rw;
      sljit_uw rx = (sljit_uw)node->rx;
      sljit_uw p = (sljit_uw)ptr;

      if (p >= rw && p < rw + node->size)
      {
         ptr = (void *)(rx + (p - rw));
         break;
      }
      if (p >= rx && p < rx + node->size)
         break;
   }
   SLJIT_ALLOCATOR_UNLOCK();

   return ptr;
}

void nx_sljit_free_exec(void *ptr)
{
   nx_sljit_free_exec_core(nx_sljit_to_rx(ptr));
}

/* Keep the standard sljit name working too, in case a cached object file was
   compiled before the SLJIT_FREE_EXEC override was in place. */
void sljit_free_exec(void *ptr)
{
   nx_sljit_free_exec_core(nx_sljit_to_rx(ptr));
}

#endif /* __SWITCH__ / HX_NX */
