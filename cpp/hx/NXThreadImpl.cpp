#include <hxcpp.h>
#include <thread>
#include <array>
#include <atomic>
#include <cstdio>
#include <system_error>
#include <hx/thread/CountingSemaphore.hpp>
#include "thread/ThreadImpl.hpp"

#if defined(HX_NX)

// NXThreadImpl - Nintendo Switch tweak for libhxcpp's thread implementation.
// Enabled with -D HXCPP_NX_THREAD_NO_FIX (see xml/nx-files.xml).
//
// libhxcpp detaches every std::thread right after creating it, and detaches it
// again when the ThreadImpl is finalised. On devkitA64 libsysbase ignores
// PTHREAD_CREATE_DETACHED and only pthread_join() frees the stack, the handle
// and the __pthread_t (threadWaitForExit + threadClose + __libnx_free). A
// detached thread therefore leaks roughly one stack per finished thread, and
// once pthread_create() runs out hx::thread::Thread_obj::create() reports
// "Could not create thread".
//
// On Switch, thread_local destructors do NOT run when a thread finishes.
// The ThreadInfoHolder's destructor (which calls GCRemoveRoot) never runs,
// so the ThreadImpl is never collected, finalise never runs, and the join
// never happens. This patch removes the GC root explicitly at the end of
// run(), before the thread exits.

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
}

hx::thread::Thread hx::thread::Thread_obj::create(CreateFunction job)
{
#ifdef __EMSCRIPTEN__
	return hx::Throw(HX_CSTRING("Threads are not supported on Emscripten"));
#else

	auto semaphore = new hx::thread::CountingSemaphore_obj(0);
	ThreadImpl_obj* obj;
	try
	{
		obj = new ThreadImpl_obj(nextThreadnumber++, job, semaphore);
	}
	catch (const std::system_error&)
	{
		return hx::Throw(HX_CSTRING("Could not create thread"));
	}

	hx::GCSetFinalizer(obj, ThreadImpl_obj::finalise);
	hx::GCPrepareMultiThreaded();
	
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
	: thread(run, _thread, _job, _semaphore)
	, handle(thread.native_handle())
	, ownsHandle(false)
{
	// HX_WINDOWS is defined, so thread.detach() is skipped.
	// The thread stays joinable; the finaliser calls join() instead.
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

	// On Switch, only pthread_join() frees the stack, handle and __pthread_t.
	// detach() returns ENOSYS (ignored by libsysbase).
	if (native->thread.joinable())
	{
		native->thread.join();
	}
}

#endif

#endif // defined(HX_NX)
