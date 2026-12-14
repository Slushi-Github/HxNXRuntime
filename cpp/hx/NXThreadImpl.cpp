#include <hxcpp.h>
#include <thread>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <hx/thread/CountingSemaphore.hpp>
#include "thread/ThreadImpl.hpp"

#include <malloc.h>
#include <switch.h>

extern "C"
{
	extern char* fake_heap_start;
	extern char* fake_heap_end;
}

#if defined(HX_NX)

// NXThreadImpl - Nintendo Switch tweak for libhxcpp's thread implementation.
//
// On Switch a Haxe thread must not allocate memory to be born. hbloader runs
// the NRO inside its own process and only leaves the app the memory the NRO did
// not use; a Vulkan build (static Mesa/NVK) is ~47 MB and leaves roughly 8 MB of
// heap. Lime's preloader creates its worker threads almost immediately, when the
// newlib arena is nearly full (~150 KB free). Asking malloc for a 68 KB stack +
// TLS + reent at that point makes newlib grow the heap through sbrk, and that
// growth has been seen to abort inside _malloc_r instead of returning NULL.
//
// So the stacks come from a block in .bss (module memory is always mapped and
// writable, while pages handed out by memalign can be uncommitted), and
// threadCreate() is given that memory directly (each slot is page aligned and
// holds stack + reent + TLS, as libnx expects). Finished threads are closed and
// their slot reused the next time a thread is created. If every slot is busy the
// job runs on the calling thread instead of allocating a stack.
//
// At exit the pool must be shut down explicitly (shutdownPool()): threadCreate
// maps a mirror of the .bss stack that lives until threadClose(), and while
// that mirror exists hbloader cannot unmap the NRO's .data/.bss code memory on
// the way out (svcUnmapProcessCodeMemory fails, diagAbort 2347-0026). With the
// old pthread stacks in the heap this could not happen.
//
// The original implementation used std::thread; libhxcpp detaches it right after
// creating it, and on devkitA64 libsysbase ignores PTHREAD_CREATE_DETACHED, so a
// detached thread leaked its stack ("Could not create thread" after ~95
// threads). Also, thread_local destructors do NOT run when a Switch thread
// finishes, so the ThreadInfoHolder's destructor (which calls GCRemoveRoot)
// never ran; run() removes that GC root explicitly instead.

namespace
{
	struct ThreadInfoHolder
	{
		hx::Object** root = nullptr;

		~ThreadInfoHolder()
		{
			if (root)
			{
				hx::GCRemoveRoot(root);
				delete root;
			}
		}

		void set(hx::Object** _root)
		{
			root = _root;
		}

		hx::thread::ThreadImpl_obj* get() const
		{
			return root ? reinterpret_cast<hx::thread::ThreadImpl_obj*>(*root) : nullptr;
		}
	};

	thread_local ThreadInfoHolder tls;

	// 0 is the main thread's: static initialisation runs on it
	std::atomic_int nextThreadnumber(1);
	const std::thread::id mainThreadId = std::this_thread::get_id();
	thread_local int attachedId = -1;

	// Reserved thread stacks (see the comment at the top of the file).
	constexpr int nxPoolSlots = 8;
	constexpr size_t nxPoolSlotSize = 0x12000; // 72 KB: ~71 KB stack + TLS + reent

	// How far the heap really extends, in bytes after fake_heap_start.
	u64 nxHeapMappedSize = 0;
	u64 nxHeapLimitSize = 0;

	// Under hbloader, libnx computes fake_heap_end from process memory info, and
	// that limit can be far beyond the pages hbloader actually mapped for the
	// NRO. sbrk() then happily moves the break into unmapped memory, and the
	// first write to it is a data abort: that is the crash inside _malloc_r, the
	// 0xd401 from svcMapMemory and the abort in the memset below. Clamp the
	// limit to the mapped part so malloc returns NULL instead of poisoning the
	// heap with memory that does not exist.
	void clampHeapToMappedMemory()
	{
		if (!fake_heap_start || !fake_heap_end || fake_heap_end <= fake_heap_start)
			return;

		const u64 start = (u64)fake_heap_start;
		const u64 limit = (u64)fake_heap_end;

		nxHeapLimitSize = limit - start;

		u64 addr = start;

		while (addr < limit)
		{
			MemoryInfo info = {};
			u32 pageInfo = 0;

			if (R_FAILED(svcQueryMemory(&info, &pageInfo, addr)))
				break;

			if (info.type == MemType_Unmapped)
				break;

			u64 next = info.addr + info.size;

			if (next <= addr)
				break;

			addr = next;
		}

		if (addr < limit)
			fake_heap_end = (char*)addr;

		nxHeapMappedSize = addr - start;
	}

	struct NxStackSlot
	{
		void* mem = nullptr;
		Thread thread = {};
		// Owner while the OS thread is alive. Cleared when the thread is closed,
		// so the slot can be handed to the next thread.
		void* owner = nullptr;
	};

	NxStackSlot nxStackSlots[nxPoolSlots];
	Mutex nxPoolMutex = 0;
	bool nxPoolReady = false;

	// The stacks live in .bss, not in the heap. memalign() hands back pages that
	// the kernel reports with perm=None on some launches (the loader leaves part
	// of the heap range uncommitted), and threadCreate() then fails with 0xd401
	// when it maps the stack mirror, which left the app running its worker on the
	// main thread (black screen). Module memory is always mapped and writable.
	alignas(0x1000) u8 nxPoolMemory[nxPoolSlots * nxPoolSlotSize];

	void shutdownPool();

	void preparePool()
	{
		clampHeapToMappedMemory();

		for (int i = 0; i < nxPoolSlots; ++i)
			nxStackSlots[i].mem = nxPoolMemory + i * nxPoolSlotSize;

		nxPoolReady = true;

		// Close every stack mirror before returning to hbloader (see
		// shutdownPool()). Registered here, on first use, so apps that exit
		// through exit() (Sys.exit) run it during __call_exitprocs, before the
		// __nx_exit trampoline hands control back to the loader.
		atexit(shutdownPool);
	}

	// Closing the pool down at exit. threadCreate() maps a mirror of each
	// .bss stack, and that mirror lives until threadClose(). The stacks are in
	// the NRO's .data/.bss code-memory segment, so a mirror that is still alive
	// when the NRO returns makes hbloader's svcUnmapProcessCodeMemory for that
	// segment fail: diagAbort(2347-0026), the fatal-error dialog on every clean
	// exit. (With pthread stacks in the heap this never happened, because the
	// heap is not code memory.)
	//
	// Finished threads are waited for briefly and closed. Threads still alive
	// after the grace period cannot be terminated from outside (Horizon has no
	// terminate-thread SVC) and idle workers blocked on a Haxe semaphore would
	// never finish, so their mirrors are closed anyway: threadClose() unmaps
	// the mirror and drops the handle, leaving the blocked thread asleep in
	// the kernel forever, exactly like the detached pthread workers the old
	// implementation abandoned on exit. The slot of the thread calling this
	// (a crash reported from a worker) is left alone.
	void shutdownPool()
	{
		static std::atomic_bool poolShutdownDone(false);

		if (poolShutdownDone.exchange(true))
			return;

		Thread open[nxPoolSlots];
		int openCount = 0;
		const Handle self = threadGetCurHandle();

		mutexLock(&nxPoolMutex);

		if (nxPoolReady)
		{
			for (auto& slot : nxStackSlots)
			{
				if (!slot.mem || !slot.owner || slot.owner == reinterpret_cast<void*>(~0ull))
					continue;

				if (!slot.thread.handle || slot.thread.handle == self)
					continue;

				open[openCount++] = slot.thread;
				slot.owner = nullptr;
			}
		}

		mutexUnlock(&nxPoolMutex);

		if (!openCount)
			return;

		// Grace period: give workers a chance to finish on their own. Poll all
		// of them together so idle workers cost one shared timeout, not one
		// per thread.
		int abandoned = openCount;

		for (int i = 0; i < 50 && abandoned > 0; ++i)
		{
			abandoned = 0;

			for (int j = 0; j < openCount; ++j)
			{
				s32 index = 0;
				Handle handle = open[j].handle;

				if (R_FAILED(svcWaitSynchronization(&index, &handle, 1, 0)))
					++abandoned;
			}

			if (abandoned)
				svcSleepThread(10000000ULL); // 10 ms
		}

		int closed = 0;

		for (int j = 0; j < openCount; ++j)
		{
			threadClose(&open[j]);
			++closed;
		}

		fprintf(stderr, "[HxNXRuntime] thread pool shutdown: %d stacks closed, %d abandoned threads\n", closed, abandoned);
	}

	// Reserved stacks currently owned by a live OS thread. The exhaustion report
	// uses it to show how full the pool is: the number is what tells a transient
	// burst apart from a leak.
	int slotsInUse()
	{
		int used = 0;

		mutexLock(&nxPoolMutex);

		for (auto& slot : nxStackSlots)
			if (slot.mem && slot.owner && slot.owner != reinterpret_cast<void*>(~0ull))
				++used;

		mutexUnlock(&nxPoolMutex);

		return used;
	}

	struct ThreadStartArgs
	{
		hx::thread::Thread_obj::CreateFunction job;
		hx::thread::ThreadImpl thread;
		hx::thread::CountingSemaphore semaphore;
	};

	// For a thread without a ThreadImpl, which current() would allocate
	int unregisteredId()
	{
		if (std::this_thread::get_id() == mainThreadId)
			return 0;
		if (attachedId < 0)
			attachedId = nextThreadnumber++;
		return attachedId;
	}

	// Patched run(): removes the GC root before the thread exits.
	// On Switch, thread_local destructors don't run, so without this
	// the root stays forever and the ThreadImpl is never collected.
	void run(hx::thread::ThreadImpl thread, hx::thread::Thread_obj::CreateFunction job, hx::thread::CountingSemaphore semaphore)
	{
		auto root = new hx::Object* { thread.GetPtr() };

		hx::GCAddRoot(root);

		tls.set(root);

		auto info = std::array<hx::thread::ThreadImpl_obj*, 2>{ thread.GetPtr(), nullptr };

		hx::SetTopOfStack(reinterpret_cast<int*>(&info[1]), true);

		semaphore->release();

		try
		{
			job();
		}
		catch(Dynamic e)
		{
			hx::strbuf buf;
			String err = e==null() ? HX_CSTRING("null") : e->toString();
			fprintf(stderr, "Uncaught exception in thread: %s\n", err.utf8_str(&buf));
		}
		catch(...)
		{
			fprintf(stderr, "Uncaught native exception in thread\n");
		}

		// >>> FIX: remove the GC root so ThreadImpl becomes garbage <<<
		// On Switch, thread_local destructors don't run when the thread
		// exits, so this is the only place where the root gets removed.
		if (root)
		{
			hx::GCRemoveRoot(root);
			delete root;
		}

		hx::UnregisterCurrentThread();
	}

	void entryMain(void* arg)
	{
		auto args = static_cast<ThreadStartArgs*>(arg);

		// Keep the values in this frame: the heap block is not visible to the GC.
		auto job = args->job;
		auto thread = args->thread;
		auto semaphore = args->semaphore;

		delete args;

		run(thread, job, semaphore);
	}

	// Entry point for the threads started on a reserved stack (libnx API).
	void threadEntryNx(void* arg)
	{
		entryMain(arg);
	}

	// Last resort when every reserved stack is busy. Run the job on the calling
	// thread instead of allocating one: with the heap this tight a malloc for a
	// stack can abort inside _malloc_r instead of returning NULL, and the
	// exception path needs memory to unwind as well. The caller's stack is
	// already registered with the GC, so only the thread-local ThreadImpl is
	// swapped to keep Thread.current() pointing at the thread the job was
	// created for.
	void runInline(hx::thread::ThreadImpl thread, hx::thread::Thread_obj::CreateFunction job, hx::thread::CountingSemaphore semaphore)
	{
		ThreadInfoHolder saved = tls;

		auto root = new hx::Object* { thread.GetPtr() };

		hx::GCAddRoot(root);
		tls.set(root);

		semaphore->release();

		try
		{
			job();
		}
		catch(Dynamic e)
		{
			hx::strbuf buf;
			String err = e==null() ? HX_CSTRING("null") : e->toString();
			fprintf(stderr, "Uncaught exception in thread: %s\n", err.utf8_str(&buf));
		}
		catch(...)
		{
			fprintf(stderr, "Uncaught native exception in thread\n");
		}

		tls = saved;

		if (root)
		{
			hx::GCRemoveRoot(root);
			delete root;
		}
	}
}

// Closes every reserved stack (see shutdownPool()). The atexit handler
// registered in preparePool() runs it on exit(); the crash handler and the
// applet guard also call it before their _Exit(), since _Exit skips atexit.
extern "C" void nxThreadPoolShutdown (void)
{
	shutdownPool();
}

hx::thread::Thread hx::thread::Thread_obj::create(CreateFunction job)
{
#ifdef __EMSCRIPTEN__
	return hx::Throw(HX_CSTRING("Threads are not supported on Emscripten"));
#else

	auto semaphore = new hx::thread::CountingSemaphore_obj(0);

	ThreadImpl_obj* obj = new ThreadImpl_obj(nextThreadnumber++, job, semaphore);

	hx::GCSetFinalizer(obj, ThreadImpl_obj::finalise);
	hx::GCPrepareMultiThreaded();

	if (!obj->native->ownsHandle)
	{
		// No reserved stack was available: every slot is owned by a live thread,
		// or threadCreate/threadStart failed. Run the job on this thread so the
		// caller does not block forever on the semaphore below.
		//
		// Report every occurrence, not once: the count is what tells a transient
		// burst apart from a leak. A job that never returns (a FixedThreadPool
		// worker loop, for instance) blocks the caller here for good, so the
		// message names that failure mode explicitly.
		fprintf(stderr,
			"[HxNXRuntime] thread #%d: no reserved stack available (%d/%d in use), "
			"running the job on the calling thread. A job that never returns "
			"(e.g. a FixedThreadPool worker loop) blocks this thread for good.\n",
			obj->id, slotsInUse(), nxPoolSlots);

		runInline(obj, job, semaphore);
	}

	semaphore->acquire();

	return hx::thread::Thread{ obj };
#endif
}

String hx::thread::ThreadImpl_obj::toString()
{
	return String(id);
}

hx::thread::Thread hx::thread::Thread_obj::current()
{
	auto info = tls.get();
	if (nullptr == info)
	{
		info = new ThreadImpl_obj(unregisteredId());

		auto root = new hx::Object* { info };

		hx::GCSetFinalizer(info, ThreadImpl_obj::finalise);
		hx::GCAddRoot(root);

		tls.set(root);
	}

	return Thread{ info };
}

int hx::thread::Thread_obj::id()
{
	auto info = tls.get();

	if (nullptr == info)
	{
		return unregisteredId();
	}
	else
	{
		return info->id;
	}
}

void hx::thread::ThreadImpl_obj::makeArrays()
{
	HX_INCREMENTAL_MUTATION(this);
#if (HXCPP_API_LEVEL >= 500)
	scratch = Array<uint8_t>(std::numeric_limits<uint16_t>::max(), std::numeric_limits<uint16_t>::max());
#endif
	slots = Array<Dynamic>(0, 0);
	localSlots = Array<Dynamic>(0, 0);
	localGenerations = Array<int>(0, 0);
}

hx::thread::ThreadImpl_obj::ThreadImpl_obj(const int _id)
	: id(_id)
	, native(nullptr)
{
	makeArrays();
	native = new Native();
	HX_OBJ_WB_NEW_MARKED_OBJECT(this);
}

hx::thread::ThreadImpl_obj::ThreadImpl_obj(const int _id, Thread_obj::CreateFunction _job, CountingSemaphore _semaphore)
	: id(_id)
	, native(nullptr)
{
	makeArrays();
	native = new Native(_job, this, _semaphore);
	HX_OBJ_WB_NEW_MARKED_OBJECT(this);
}

hx::thread::ThreadImpl_obj::Native::Native(Thread_obj::CreateFunction _job, ThreadImpl _thread, CountingSemaphore _semaphore)
	: thread()
	, handle(nullptr)
	, ownsHandle(false)
{
	auto args = new ThreadStartArgs { _job, _thread, _semaphore };

	// Pick a reserved stack. threadCreate() receives the memory explicitly, so
	// no newlib allocation is involved. Stacks of threads that already finished
	// are closed here and handed to the new thread: their ThreadImpl may still
	// be waiting for the GC, but the OS thread is gone and libnx told us so.
	NxStackSlot* slot = nullptr;

	mutexLock(&nxPoolMutex);

	if (!nxPoolReady)
		preparePool();

	for (auto& candidate : nxStackSlots)
	{
		if (!candidate.mem)
			continue;

		if (candidate.owner)
		{
			s32 index = 0;
			Handle handle = candidate.thread.handle;

			// Timeout 0: reports whether the thread already finished.
			if (R_FAILED(svcWaitSynchronization(&index, &handle, 1, 0)))
				continue;

			threadClose(&candidate.thread);
			candidate.owner = nullptr;
		}

		slot = &candidate;
		slot->owner = this;

		break;
	}

	mutexUnlock(&nxPoolMutex);

	static std::atomic_bool failReported(false);

	if (slot)
	{
		static std::atomic_bool boundsReported(false);

		if (!boundsReported.exchange(true))
		{
			fprintf(stderr, "[HxNXRuntime] heap %llu/%llu KB, %d stacks in .bss at %p\n",
				(unsigned long long)(nxHeapMappedSize / 1024),
				(unsigned long long)(nxHeapLimitSize / 1024),
				nxPoolSlots, (void*)nxPoolMemory);
		}

		Result rc = threadCreate(&slot->thread, threadEntryNx, args, slot->mem, nxPoolSlotSize, 0x2C, -2);

		if (R_SUCCEEDED(rc))
		{
			// threadCreate() only prepares the thread; threadStart() runs it
			// (this is what libsysbase's pthread wrapper does as well).
			rc = threadStart(&slot->thread);

			if (R_SUCCEEDED(rc))
			{
				static std::atomic_bool poolReported(false);

				if (!poolReported.exchange(true))
					fprintf(stderr, "[HxNXRuntime] Haxe threads use the reserved stacks\n");

				// The address of the slot tells finalise() how to release it.
				handle = reinterpret_cast<std::thread::native_handle_type>(slot);
				ownsHandle = true;

				return;
			}

			if (!failReported.exchange(true))
				fprintf(stderr, "[HxNXRuntime] threadStart failed: 0x%x\n", rc);
		}
		else if (!failReported.exchange(true))
		{
			fprintf(stderr, "[HxNXRuntime] threadCreate failed: 0x%x (slot=%p)\n", rc, slot->mem);
		}

		threadClose(&slot->thread);

		mutexLock(&nxPoolMutex);
		slot->owner = reinterpret_cast<void*>(~0ull); // never reuse this stack
		mutexUnlock(&nxPoolMutex);
	}
	// No usable stack (the pool is exhausted, or threadCreate/threadStart failed
	// above): create() runs the job on the calling thread and reports it there.

	delete args;
}

Dynamic hx::thread::ThreadImpl_obj::getSlot(const int id)
{
	return slots[id];
}

void hx::thread::ThreadImpl_obj::setSlot(const int id, const Dynamic& obj)
{
	slots->__SetItem(id, obj);
}

Dynamic hx::thread::ThreadImpl_obj::getLocal(const int slot, const int generation)
{
	if (slot >= localGenerations->length || localGenerations[slot] != generation)
	{
		if (slot < localSlots->length)
			localSlots->__SetItem(slot, null());
		return null();
	}
	return localSlots[slot];
}

void hx::thread::ThreadImpl_obj::setLocal(const int slot, const int generation, const Dynamic& obj)
{
	localSlots->__SetItem(slot, obj);
	localGenerations[slot] = generation;
}

void hx::thread::ThreadImpl_obj::__Mark(HX_MARK_PARAMS)
{
	HX_MARK_MEMBER(scratch);
	HX_MARK_MEMBER(slots);
	for (int i = 0; localSlots.mPtr && i < localSlots->length; i++)
		if (i >= localGenerations->length || localGenerations[i] != ThreadLocalLiveGeneration(i))
			localSlots->__unsafe_set(i, null());
	HX_MARK_MEMBER(localSlots);
	HX_MARK_MEMBER(localGenerations);
}

#ifdef HXCPP_VISIT_ALLOCS

void hx::thread::ThreadImpl_obj::__Visit(HX_VISIT_PARAMS)
{
	HX_VISIT_MEMBER(scratch);
	HX_VISIT_MEMBER(slots);
	HX_VISIT_MEMBER(localSlots);
	HX_VISIT_MEMBER(localGenerations);
}

void hx::thread::ThreadImpl_obj::finalise(hx::Object* obj)
{
	auto thread = reinterpret_cast<ThreadImpl_obj*>(obj);
	auto native = std::unique_ptr<ThreadImpl_obj::Native>{ thread->native };

	// Give the reserved stack back, but only if the slot is still ours: a new
	// thread may already have taken it over (finished threads are reclaimed when
	// the next one is created, without waiting for this finaliser to run).
	if (!native->ownsHandle || !native->handle)
		return;

	mutexLock(&nxPoolMutex);

	for (auto& slot : nxStackSlots)
	{
		if (reinterpret_cast<std::thread::native_handle_type>(&slot) != native->handle)
			continue;

		if (slot.owner == native.get())
		{
			threadWaitForExit(&slot.thread);
			threadClose(&slot.thread);
			slot.owner = nullptr;
		}

		break;
	}

	mutexUnlock(&nxPoolMutex);

	native->handle = nullptr;
	native->ownsHandle = false;
}

#endif

#endif // defined(HX_NX)
