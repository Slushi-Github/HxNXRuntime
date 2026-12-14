<h1 align="center">HxNXRuntime</h1>
<h2 align="center">A Nintendo Switch target for libhxcpp</h2>

So, forking HXCPP every time it's a lot of work for me... Why not find a way to compile the Switch with HXCPP without modifying HXCPP?

This is HxNXRuntime, a Nintendo Switch runtime support for [libhxcpp](https://github.com/openfl/libhxcpp), injected into the build **without forking hxcpp**.

HxNXRuntime adds the NX toolchain, the NX runtime sources and the socket lifecycle and more, on top of an unmodified libhxcpp. libhxcpp stays clean, so it can be updated independently!

> **Requires libhxcpp.** Stock hxcpp is rejected at compile time with a clear error.

> **Status:** ultra-experimental, tested on real hardware (Nintendo Switch V2, HorizonOS 22.5.0, Atmosphere 1.11.2) with Haxe 4.3.7 and libhxcpp 6.0.0.

> **About the future of hxcpp-nx:** I'm planning to keep HxNXRuntime as a separate library for the moment, and to make libhxcpp more feature-complete. The current version is a proof-of-concept, this is a very different way for me of integrating the Switch support to HXCPP and Haxe, but I think it's the future and the best way to support the creating homebrew with Haxe on the Switch.

## What it does

- Installs the hxcpp toolchain for devkitA64 / libnx.
- Replaces the host-specific runtime sources with NX implementations/fixes:
  - Std: `File`, `Sys`, `Process` and `Socket`
  - `Date`
  - Threads
  - SSL/mbedTLS, loading the console's root certificates
  - CPPIA
- Owns the libnx socket lifecycle:
  - starts the default socket before Haxe runs, and
  - closes it with `socketExit()` on normal exit, on `exit()`, and after an uncaught Haxe exception.
- Adds the official `nx_perf_*` performance API (`apm:am` + `applet`).
- Offers an optional `HXCPP_HX_NX_SYS_EXTRA` mode (disabled by default) with an in-memory environment and a working current directory.
- Implements a native crash handler, with optional crash reports to the SD card.
- Refuses to start in applet mode when the project opts in, with a graphical notice and a clean return to hbmenu.
- Keeps libhxcpp untouched: every NX change lives in this library.

## Requirements

- Haxe 4.3.x
- devkitPro with devkitA64 and libnx (`DEVKITPRO` set)
- [libhxcpp](https://github.com/openfl/libhxcpp) (not stock hxcpp)
- [hx_libnx](https://github.com/Slushi-Github/hx_libnx) for the Switch bindings
- [HaxeNXCompiler](https://github.com/Slushi-Github/HaxeNXCompiler) or Lime (Coming soon)

The first macro in `extraParams.hxml` checks `DEVKITPRO`, the libnx headers and library, and the devkitA64 tools before compiling. If something is missing it stops with a single list of what was not found.

## Installation

```bash
# libhxcpp, the runtime HxNXRuntime extends
haxelib git libhxcpp https://github.com/openfl/libhxcpp

# Make "-lib hxcpp" resolve to libhxcpp
haxelib run libhxcpp setup
```

```bash
# Nintendo Switch bindings
haxelib git hx_libnx https://github.com/Slushi-Github/hx_libnx
```

```bash
# HxNXRuntime
haxelib git hx-nx-runtime https://github.com/Slushi-Github/HxNXRuntime
```

For a local checkout:

```bash
haxelib dev hx-nx-runtime /path/to/HxNXRuntime
```

## Usage

### With HaxeNXCompiler 4.0.0+

Nothing to add. The compiler injects `-lib hx-nx-runtime` automatically, so declaring it in `HxNXProject.xml` is optional (it is not duplicated).

### With ~~Lime-NX~~ Lime-Switch

Lime-Switch is for now not published yet. 

But the process is automatically injected and done with original Lime, more info when Lime-NX is published.

### With plain hxcpp / hxml

Just add the library:

```hxml
-cp source
-main Main
-lib hxcpp
-lib hx_libnx
-lib hx-nx-runtime
-cpp output
```

But, this method is not recommended, it just create a `.a` library, which is not what you want, it's not a executable for the Switch.

# What it does in detail

HxNXRuntime's `extraParams.hxml` adds the NX configuration:

```hxml
--macro nx.Preflight.init() // Checks for devkitA64 and libnx
-D nx                       // Define an (internal) target flag
-D HX_NX                    // Define an target flag
-D toolchain=nx             // Use the NX toolchain
-D BINDIR=Switch            // Define a bindir
-D USING_HX_NX_RUNTIME      // Define a util flag for differentiating between HxNXRuntime and hxcpp-nx
--macro nx.CrashDefines.init() // Sets crash handler defines
--macro nx.Build.init()        // Sets build defines
```

## Socket lifecycle

The runtime starts `socketInitializeDefault()` from a static constructor, before `main()` and therefore before any Haxe code. It only does so when the socket is not already running, and only calls `socketExit()` if it was the one that started it.

`socketExit()` is registered with `atexit()`, so it runs when:

- `main()` returns normally,
- the crash handler catches an uncaught Haxe exception and returns,
- the program calls `exit()`.

You do not need to call `socketInitializeDefault()` or `socketExit()` from Haxe.

The same module owns the nxlink connection. HxNXRuntime provides
`nxlinkConnectToHost()` (the function `nxlinkStdio()` calls) with libnx's
behaviour plus tracking: the returned descriptor is closed on exit. The close
only runs while the descriptor still belongs to nxlink (checked with
`getpeername()` against `__nxlink_host`), so it is safe if the program or libnx
already closed it, and it is safe to call more than once. Because nxlink
`dup2()`s its socket onto `stdout`/`stderr`, those two descriptors are released
too when they still point at the nxlink socket.

## Root certificates (HTTPS)

`sys.ssl.Socket` verifies the server against a CA chain, and Haxe caches that
chain in `Socket.DEFAULT_CA` for the rest of the process. HxNXRuntime loads it
from the console with libnx `sslGetCertificates` (`SslCaCertificateId_All`).

The console's own store always wins. On some boots/firmwares libnx's own
post-check rejects the output of `sslGetCertificates` with
`LibnxError_ShouldNotHappen` (`0x6159`) before returning any entry. Firmware
22.5.0 does this consistently, even after retrying with a much larger buffer.
In that case the runtime reads the service output directly: it recovers the
entry count from the terminator entry, treats already-converted pointers and
raw offsets correctly, and checks every certificate against the buffer bounds
before parsing it. Any root recovered this way is still used before the
fallback, so a partial store is preferred over the bundle.

`cpp/ssl/NXExtraCACerts.h` embeds the Mozilla CA bundle
(https://curl.se/ca/cacert.pem, snapshot 2026-12-14, 113 roots) and the runtime
parses it **only when the system store produced no usable root at all**.
Verification stays enabled either way; the bundle only supplies the same public
roots browsers trust.

The `[HxNXRuntime/ssl]` lines on `nxlink` are printed only when the store has a
problem (service error, size query failure, allocation failure, a rejected
buffer, or no usable root), so a normal boot stays quiet. To refresh the
bundle, download `https://curl.se/ca/cacert.pem` and regenerate
`cpp/ssl/NXExtraCACerts.h` from its certificate blocks.

## Threads

Three Switch-specific fixes are applied to the hxcpp/libstdc++ thread runtime:

- `xml/nx-files.xml` swaps the semaphore implementation inside hxcpp's `runtime` group. libhxcpp would otherwise pick `CountingSemaphore.unsupported.cpp` on Switch, whose `acquire()`/`release()` throw `"Unsupported platform"`; the override keeps hxcpp's thread file list and uses the POSIX one instead (newlib/libnx provide `sem_init`/`sem_wait`/`sem_post` through `libsysbase`).
- `cpp/nx/NXThreads.cpp` supplies `__syscall_thread_detach`. DevKitA64's
  `libsysbase` implements `pthread_detach()` as a jump through that hook but
  does not install it, so `pthread_detach()` returns `ENOSYS` (88); libstdc++
  turns that into a `std::system_error` from `std::thread::detach()`, and the
  exception destroys the still-joinable `std::thread`, whose destructor calls
  `std::terminate()`, which throws the `"<none>"` abort with no active exception. The
  no-op hook makes `pthread_detach()` succeed without doing anything. This is
  always needed: without it, creating a thread crashes immediately. With the
  leak fix (default), `NXThreadImpl.cpp` never calls `detach()` because it does
  not use `std::thread`/`pthread` at all (see below), so the hook is a safety
  net for any other code that detaches threads; the stock libhxcpp
  `ThreadImpl` calls `detach()` from both `Thread.create()` and `finalise()`, and
  the hook is required to prevent the crash there.
- **Thread memory leak fix** (default on Switch): On Switch, `thread_local` destructors are **not executed** when a thread finishes. The `ThreadInfoHolder` (which holds the GC root for the `ThreadImpl`) never runs its destructor, so the GC root is never removed, the `ThreadImpl` is never collected, `finalise()` never runs, and `pthread_join()` never frees the stack. A detached thread leaks ~128 KB of stack per finished thread, and after ~95 threads `pthread_create()` fails with `"Could not create thread"`.

  The fix (`cpp/hx/NXThreadImpl.cpp`) replaces hxcpp's `ThreadImpl.cpp` by
  default on Switch. It copies the original file and makes these changes:

  1. Threads are not created with `std::thread`/`pthread` at all, and a Haxe
     thread must not allocate memory to be born. An NRO runs inside hbloader's
     process with a reduced heap (roughly 8 MB left by a 47 MB NRO), and Lime's
     preloader creates its first worker threads while only ~150 KB of the
     malloc arena are free. Even a reduced `pthread_create()` stack does not
     fit reliably there: its internal `memalign` grows the heap through
     `sbrk`, which aborts inside `_malloc_r` instead of returning `NULL` (and
     the exception unwinder cannot `malloc` either). Eight reserved stacks of
     72 KB therefore live in a `.bss` block (module memory is always mapped
     and writable, unlike heap pages `memalign` can hand back uncommitted —
     those report `perm=None` and `threadCreate()` then fails with `0xd401`
     when it maps the stack mirror). Each slot is page aligned and holds
     stack + reent + TLS, as libnx expects; `threadCreate()` is given the
     memory directly and `threadStart()` runs it, so creating a thread
     allocates nothing. The `std::thread` member of `Native` is left
     default-constructed and the slot is identified by its `handle` field.
     On first use the heap limit is also clamped to the part of
     `fake_heap_start..fake_heap_end` that `svcQueryMemory` reports as mapped,
     so `malloc` returns `NULL` instead of handing out pages that do not exist.
  2. Finished threads are reused. When a thread is created, a slot whose OS
     thread already finished (`svcWaitSynchronization` with timeout 0) is
     closed and handed to the new thread, without waiting for the old
     `ThreadImpl`'s GC finaliser. `finalise()` gives the stack back
     (`threadWaitForExit` + `threadClose`) only if the slot is still its own.
  3. If every reserved stack is busy (or `threadCreate`/`threadStart` fails),
     the job runs inline on the calling thread (with `Thread.current()` still
     pointing at the new `ThreadImpl`) instead of allocating or throwing, so
     the caller does not deadlock on the creation semaphore.
  4. At the end of `run()`, the GC root is removed **explicitly**
     (`GCRemoveRoot` + `delete`) before the thread exits, so the `ThreadImpl`
     becomes garbage immediately and the finaliser can free the slot.
  5. The pool is shut down at exit (`nxThreadPoolShutdown()`, registered with
     `atexit()` on first use; the crash handler and applet guard also call it
     before their `_Exit()`, which skips `atexit`).
     `threadCreate()` maps a mirror of each `.bss` stack that lives until
     `threadClose()`; while a mirror is alive, hbloader cannot
     `svcUnmapProcessCodeMemory` the NRO's `.data`/`.bss` segment on the way
     out and aborts with `2347-0026`, showing the fatal-error dialog on every
     clean exit. (Heap/`pthread` stacks could never cause this: the heap is
     not code memory.) Shutdown waits briefly (~0.5 s) for workers to finish,
     then closes every remaining mirror. Threads still blocked at that point
     cannot be terminated from outside (Horizon has no terminate-thread SVC);
     closing the mirror leaves them asleep in the kernel, exactly like the
     detached `pthread` workers the old implementation abandoned on exit.

  This replaces the original approach of relying on `thread_local` destructors, which do not run on Switch. There is no opt-out: the override is always applied on Switch.

  **At most eight Haxe threads can be alive at once.** A reserved stack belongs
  to its OS thread for as long as the thread exists, not only while it runs: a
  worker blocked on an empty queue still owns a slot. Slots are reclaimed
  lazily, on the next `Thread.create()`, when `svcWaitSynchronization` reports
  the old thread finished. When every slot is busy, `Thread.create()` runs the
  job on the calling thread and logs it on **every** occurrence, with the pool
  occupancy. That fallback is only safe for short jobs: a body that never
  returns (a `FixedThreadPool` worker loop, for instance) blocks the caller for
  good. Code that builds a new `FixedThreadPool` on every call — Psych Engine's
  `LoadingState._startPool()` does — orphans the previous workers and leaks
  slots; reuse a single pool instead.

`NXThreads.h` is force-included by the toolchain and its static anchor keeps the archive member in the link, because the `libsysbase` reference is weak.

There is a fix on libhxcpp ([OpenFL/libhxcpp#502](https://github.com/openfl/libhxcpp/issues/502), [OpenFL/libhxcpp#503](https://github.com/openfl/libhxcpp/pull/503)) for prevent  `pthread_detach()` can throw an `ENOSYS` and then `std::system_error`, which is a crash, it just prints a warning instead of crashing, but not detach the thread. But even with that, it's work of this runtime of really detaching threads for prevent the leak, HxNXRuntime will still have their own change of `__syscall_thread_detach` to make it work and prevent the crashes when another thing that aren't by libhxcpp tries to detach a thread.

## CPPIA and the SLJIT JIT

`hxcpp` can load `.cppia` scripts at runtime. With the `scriptable` define, the
host also gets the cppia compiler and, when the platform allows it, a JIT
built on [SLJIT](https://github.com/zherczeg/sljit) that turns script
functions into native ARM64 code. The stock configuration does not build on
Switch because devkitA64 has no `sys/mman.h`, so HxNXRuntime supplies the
executable-memory backend on top of libnx's JIT API.

To use scripts in a project:

```xml
<haxedef name="scriptable" />
```

That single define builds the `cppia` group (SLJIT + the cppia compiler) and
defines `HXCPP_SCRIPTABLE`. `CPPIA_JIT` is defined by the toolchain unless
`CPPIA_NO_JIT` is set, so the JIT is enabled by default.

At runtime cppia is still opt-in. Enable it once before loading a module:

```haxe
cpp.cppia.Host.enableJit(true);

var module = cpp.cppia.Module.fromData(bytes.getData());
module.boot();
module.run();
```

`enableJit(true)` only reports that the program will run compiled scripts; if
the JIT cannot start, the module falls back to the interpreter.

### How the Switch CPPIA backend works

The NX toolchain defines `HXCPP_ARM64` for the compiler. `CppiaCompiler.h` in
libhxcpp does not auto-detect the CPU: it chooses SLJIT's backend from hxcpp's
defines, and without `HXCPP_ARM64` it falls back to `HXCPP_M64` and selects the
x86 backend.

`xml/nx-files.xml` force-includes `cpp/cppia/NXSljit.h` into the `cppia`
group only. That header reconfigures SLJIT before `sljitLir.c` is compiled:

- `SLJIT_UTIL_STACK=0` and `SLJIT_EXECUTABLE_ALLOCATOR=0` remove the
  `mmap`-based allocators and the stack helpers, which devkitA64 does not
  provide.
- `SLJIT_PROT_EXECUTABLE_ALLOCATOR=1` keeps the executable-offset arithmetic
  (the JIT writes to one alias and executes from another).
- `SLJIT_MALLOC_EXEC`, `SLJIT_FREE_EXEC` and `SLJIT_EXEC_OFFSET` are pointed at
  the allocator implemented in `cpp/cppia/NXSljitAllocator.cpp`.

The allocator reuses hxcpp's chunked allocator
(`sljit_src/allocator_src/sljitExecAllocatorCore.c`) and replaces only
`alloc_chunk`/`free_chunk` plus the lock. Each chunk is registered with libnx:

- `jitCreate(JitType_CodeMemory, size, &size)` reserves the RW mapping.
- `jitTransitionToExecutable(&jit)` creates the RX alias immediately, because
  SLJIT flushes the instruction cache through the RX address while generating
  code.
- The `Jit` handle and both aliases live in a heap node, not inside the chunk
  mapping. `jitClose` unmaps the RW alias before reading the rest of the handle,
  so storing it in the chunk would fault on close. The chunk header only holds
  the RX alias (for SLJIT's offset arithmetic) and a pointer to the node.
- The allocator registers `atexit(nx_sljit_close_all)`: hbloader reuses the
  process when the `.nro` returns to hbmenu, so every executable chunk is
  released on exit. Leaking them crashes the next program.

libnx requires the process to be allowed to use the JIT. On a retail console
that permission depends on the loader; if `jitCreate` fails, cppia scripts
still run through the interpreter.

### Opting out

If the JIT backend causes problems, or the program runs somewhere that cannot
map executable memory, disable it:

```xml
<!-- Interpret cppia: no SLJIT at all (smallest binary) -->
<haxedef name="CPPIA_NO_JIT" />
```

With `CPPIA_NO_JIT`, `CppiaCompiler.cpp` (the file that pulls in SLJIT) is not
compiled, so the executable-memory backend is not needed either. Scripts still
load and run through the interpreter, but slower.

## MySQL client fixes

hxcpp's `sys.db.Mysql` client does not build on devkitA64 as-is. The `cppia`
work and the MySQL work use the same mechanism: libhxcpp stays untouched and
`xml/nx-files.xml` force-includes a small header into the affected group only.

newlib hides several POSIX declarations unless `__MISC_VISIBLE` is set or
`__POSIX_VISIBLE >= 200809`, and the mysql group inherits mbedTLS's
`_POSIX_C_SOURCE 200112L` (plus hxcpp's precompiled header). As a result:

| Symbol | Problem | Fix in `cpp/mysql/NXPosixCompat.h` |
|---|---|---|
| `strdup`, `strndup` | declaration hidden | repeated prototypes (implementations already in libc) |
| `MSG_NOSIGNAL` | macro hidden | fallback `0` (Switch has no `SIGPIPE`) |
| `INADDR_NONE` | macro hidden | `((in_addr_t)0xffffffff)` |
| `gethostbyname_r` | does not exist on Switch | inline wrapper over libnx `gethostbyname()` |

The wrapper is not reentrant (libnx has no `_r` resolver), which is fine for the
single connection the client uses. This replaces the manual patches hxcpp-nx
applied to `src/hx/libs/mysql/socket.cpp` and `my_api.cpp`.

`sys.db.Sqlite` needs two adjustments. SQLite's unix VFS references `fchown()`
and `geteuid()` unconditionally, and neither exists on devkitA64, so
`cpp/nx/NXPosixStubs.cpp` supplies weak versions (SQLite then skips the
ownership change and answers "not root"). `xml/nx-files.xml` also builds
`hxcpp_sqlite` with `SQLITE_OMIT_WAL` because WAL depends on `mmap()` and
shared memory, neither available on devkitA64. Databases then use the rollback
journal. `SQLITE_OMIT_LOAD_EXTENSION` is kept as well, since Switch builds are
static and hxcpp has no dynamic loading.

## Optional Sys extensions (`HXCPP_HX_NX_SYS_EXTRA`)

`HXCPP_HX_NX_SYS_EXTRA` is **disabled by default** and must be enabled per project. It changes how `Sys` and `FileSystem` behave, and a project that relied on the previous behaviour should keep the define off.

```xml
<haxedef name="HXCPP_HX_NX_SYS_EXTRA" />
```

Without the define, `Sys` keeps the conservative NX behaviour. With the define:

- `Sys.getEnv` / `Sys.putEnv` use a thread-safe in-memory map, since HorizonOS does not expose a process environment. `getEnv` returns `null` for missing variables, `putEnv(name, null)` removes one, and values are UTF-8 and may contain `=`. With the define on, `getenv`, `setenv`, `unsetenv` and `putenv` are routed through that same map, so native code (SDL's `SDL_getenv`, Mesa, NVK, ...) and Haxe always see the same environment.
- `Sys.getCwd` starts at the real process directory (`sdmc:/switch/` when launched from hbmenu) and always ends with `/`.
- `Sys.setCwd` accepts absolute (`sdmc:/...`) and relative paths, normalizes `.`, `..` and backslashes, checks that the target exists and then changes the real newlib/fsdev cwd, so relative `File`/`FileSystem` calls follow it. If the directory does not exist, the cwd is left unchanged.
- `FileSystem.fullPath` resolves relative paths against the current directory and returns `null` if the path does not exist.
- `Sys.programPath()` returns `argv[0]`, for example `sdmc:/switch/app.nro`.

## Performance API

These functions are for changing the performance mode of the console, and restoring the original configuration.

```haxe
// 0 = restore/default, 1 = max performance, 2 = fast load, 3 = power saver, 4 = GPU 460 MHz
  untyped __global__.nx_perf_apply(1);

// Restore the configuration captured before the first change
untyped __global__.nx_perf_restore();
```

| Profile | Value | Meaning |
|---|---:|---|
| `Default` | `0` | Restore the original configuration |
| `Performance` | `1` | Official performance clocks (GPU 384 MHz handheld / 768 MHz docked) |
| `FastLoad` | `2` | CPU 1785 MHz / minimum GPU, for loading screens |
| `PowerSaver` | `3` | Lowest official clocks for the current operation mode |
| `PerformancePlus` | `4` | Handheld GPU 460.8; docked keeps 768 MHz |

The implementation only uses interfaces Nintendo exposes to regular applications:

- `apm:am` (`apmInitialize`, `apmSetPerformanceConfiguration`)
- `applet` (`appletGetOperationMode`, `appletSetCpuBoostMode`)

It does not open any other service (`clkrst`, `pcv`, ...). Opening extra
sessions on every call churns the service-manager sessions and can leave later
service opens (audio, fs) without a free slot.

Order matters: a CPU boost mode (`FastLoad` / `Type2`) forces its own
configuration and pins the GPU at 76.8 MHz, ignoring whatever was written with
`apmSetPerformanceConfiguration`. So `nx_perf_apply` always leaves the boost
state first with `appletSetCpuBoostMode(Normal)`, writes the configurations,
and only then enters `FastLoad` if the profile asks for it. This is why
`appletCancelCpuBoostMode` is not used: on current firmware it returns success
but leaves the boost configuration active.

The active profile is also re-applied automatically when the applet regains
focus or resumes (home menu, sleep), because the system switches to a low-power
boost mode while the app is in the background and does not undo it on return.
This uses `appletHook`, so the application must pump applet messages
(`appletMainLoop`); SDL/Lime already do this in their event loop.

Useful helpers:

```haxe
untyped __global__.nx_perf_is_available();
untyped __global__.nx_perf_get_operation_mode();   // 0 = handheld, 1 = docked
untyped __global__.nx_perf_refresh();              // re-apply after dock/undock
untyped __global__.nx_perf_shutdown();
```

To keep the API available but never touch the hardware, build with:

```xml
<haxedef name="HXCPP_NX_NO_OVERCLOCK" />
```

or in plain hxml:

```hxml
-D HXCPP_NX_NO_OVERCLOCK
```

The `nx_perf_*` symbols still exist, but become stubs.

## Crash handler

Now HxNXRuntime has a crash handler, under the file `cpp/nx/NXCrash.*`. It
writes a report file under `sdmc:/switch/HxNXRuntime/nativeCrashes` or can be
saved to another location with `nxCrashInstall()`.

The crash handler uses another way to render the report on the screen, it not uses the normal libnx text console, so it uses the framebuffer to display the report using the same font as the libnx text console

This is useful, because not always the Haxe code can be catched by a normal crash handler, like the one in OpenFL? And in cases like using the applet mode, it can crash the whole system, with this handler it will just show the report on the screen, and then you can press the PLUS button (Or wait 24 seconds) to return to the homebrew menu.

The three defines that make the report useful live by default, with no manual
step:

| Stage | Where | What it does |
| --- | --- | --- |
| Haxe | `nx/CrashDefines.hx`, called from `extraParams.hxml` | Defines `HXCPP_CHECK_POINTER`, `HXCPP_STACK_TRACE` and `HXCPP_STACK_LINE` unless they are already set, so generated code carries function names and file:line |
| C++ | `xml/nx-toolchain.xml` | Forces the matching `-DHXCPP_*` macros |

`-D HXCPP_NX_NO_CRASH_HANDLER` turns both off: the macro adds nothing and the
toolchain skips the C++ flags, while `NXCrash.cpp`'s functions stay available
and simply do nothing.

At runtime, the application can sets the names shown on the
crash screen and the folder that receives the logs and what addons are used.

```cpp
nxCrashSetProgram("My Program");                   // default: "Haxe program"
nxCrashAddAddon("HaxeNXCompiler");                 // repeatable, omitted when empty
nxCrashInstall("sdmc:/switch/MyProgram/nativeCrashes"); // folder, created if missing
```

Every crash gets it's own file, `crash_YYYYMMDD_HHMMSS.log` (with `_2`, `_3`...
if two land in the same second), so reports are never mixed or overwritten.
With `nxCrashInstall(NULL)` nothing is written automatically; the crash screen
offers to save it under `sdmc:/switch/HxNXRuntime/nativeCrashes/` with the MINUS
button. When a folder is passed, the report is written there at crash time and
MINUS has nothing left to save (no duplicate files). PLUS returns to the
homebrew menu (`_Exit(0)`).

## Applet-mode guard

HxNXRuntime also has an applet-mode guard, under `cpp/nx/NXAppletMode.*`. It exists because homebrew launched from the
Album runs as a library applet, which has less memory than a full application.
A large program can run out of memory there and take the whole console down, so
the guard refuses to start instead of letting that happen.

The guard is meant to run at the very start of `main()`, before something like SDL, OpenGL, nxlink, or any Haxe code exist. It asks `appletGetAppletType()`:

| Result | What happens |
| --- | --- |
| `AppletType_Application` | Returns immediately; the program starts as usual |
| `AppletType_LibraryApplet` | Draws a notice and blocks |

When it blocks, it uses the same framebuffer renderer as the crash handler
(`NXScreen`), so there is no text console behind it and nothing is sent to
nxlink. It shows the program name, explains that the program must be started
from a full application, and waits for the PLUS button (or about 60 seconds)
before exiting.

The guard is opt-in, because not every program needs the extra memory. With
Lime-Switch, define `LIME_SWITCH_NO_APPLET` in the project:

```xml
<haxedef name="LIME_SWITCH_NO_APPLET" />
```

Then, `Main.cpp` then calls `nxAppletModeGuard("AppName")` before initialising
anything. The define only decides whether the call is emitted; the function
itself checks the applet type and lets a normal application pass.

The implementation lives in HxNXRuntime, so any project that can call the
function gets the same behavior. `NXScreen.*` is shared with `NXCrash.*` and
contains the framebuffer, the libnx font and the block-linear conversion, so
the screen code is not duplicated.

## Project layout

The project layout for details:

| Path | Purpose |
|---|---|
| `extraParams.hxml` | Selects the NX toolchain and runs `nx.Build.init()` |
| `nx/Build.hx` | Writes `toolchain/nx-toolchain.xml` into the output directory |
| `xml/nx-toolchain.xml` | devkitA64 toolchain, libnx includes, forced headers, runtime groups |
| `xml/nx-files.xml` | Replaces host runtime sources with the NX versions |
| `xml/nx-files.xml` | Also selects hxcpp's POSIX semaphore implementation on Switch |
| `cpp/nx/NXSocketRuntime.*` | Socket lifecycle and link anchor |
| `cpp/nx/NXThreads.*` | `pthread_detach` hook and link anchor |
| `cpp/hx/NXThreadImpl.cpp` | Reserved `.bss` thread-stack pool with libnx threads (no allocation at thread birth), explicit GC root removal, pool shutdown at exit, per-occurrence exhaustion report |
| `cpp/nx/NXPerformance.*` | `nx_perf_*` implementation and stubs |
| `cpp/nx/NXCrash.*` | Native Crash report handler |
| `cpp/nx/NXScreen.*` | Framebuffer text renderer shared by the crash and applet screens |
| `cpp/nx/NXAppletMode.*` | Applet-mode guard (`nxAppletModeGuard`) |
| `cpp/std/NX*.cpp` | NX implementations of File, Sys, Process and Socket |
| `cpp/std_stubs/*.h` | Stubs for missing DevkitA64/libnx headers |
| `cpp/NXDate.cpp` | NX Date implementation |
| `cpp/ssl/NXSSL*` | SSL/mbedTLS integration and root-certificate loading |
| `cpp/ssl/NXExtraCACerts.h` | Mozilla CA bundle used only when the console store yields no usable root |
| `cpp/cppia/NXSljit.h` | SLJIT configuration for Switch and allocator declarations |
| `cpp/cppia/NXSljitAllocator.cpp` | Chunked SLJIT executable allocator on libnx `jit*` |
| `cpp/mysql/NXPosixCompat.h` | POSIX symbols newlib hides in the mysql client (`strdup`, `MSG_NOSIGNAL`, `INADDR_NONE`, `gethostbyname_r`) |
| `cpp/nx/NXPosixStubs.cpp` | Weak `fchown`/`geteuid` stubs that SQLite's unix VFS references |

## Troubleshooting

### Error: `HxNXRuntime only works with libhxcpp`

`-lib hxcpp` is resolving to stock hxcpp. Install libhxcpp and run it's setup:

```bash
haxelib install libhxcpp
haxelib run libhxcpp setup
```

### Error: `Socket already initialized`

This happens if both HxNXRuntime and the legacy compiler wrapper call `socketInitializeDefault()`. Use the modern HaxeNXCompiler layout, or keep the legacy layout without HxNXRuntime.

### The compiler cannot find `hx-nx-runtime`

HaxeNXCompiler 4.0.0+ checks the required libraries before compiling and prints the install commands. For a local checkout, use

```
haxelib dev hx-nx-runtime /path/to/HxNXRuntime
``` 

or:

```
haxelib git hx-nx-runtime https://github.com/Slushi-Github/HxNXRuntime
```

## License

HxNXRuntime is released under the [MIT License](LICENSE.md).
