// Cemu libretro core - main implementation
// Routes video/audio/input through libretro frontend callbacks

#include <algorithm>
#include "util/helpers/thread_end.h"
#include <cmath>
#include <thread>
#include <chrono>
#include <deque>
#include <string>
#include <vector>
#include <cstring>
#include <cstdarg>
#include "libretro.h"
#include "SensorIndex.h"
#include "NfcInterface.h"

#include "config/CemuConfig.h"
#include "Cafe/Account/Account.h"
#include "Cafe/OS/libs/swkbd/swkbd.h"
#include "Common/http_xfer.h"
#include "Cafe/OS/libs/nlibcurl/nlibcurl.h"
#include "Cafe/OS/libs/nfc/nfc.h"
#include <boost/nowide/convert.hpp>
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"
#include "config/NetworkSettings.h"

#include "Cafe/CafeSystem.h"
#include "Cafe/IOSU/legacy/iosu_act.h"
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/OS/RPL/rpl_structs.h"
#include <charconv>
#include <fstream>
#if defined(__MINGW32__)
#include <pthread.h>
#endif
#if BOOST_OS_MACOS || BOOST_OS_IOS
#include <mach/mach.h>
#include <pthread.h>
#endif
#include "Cemu/ncrypto/ncrypto.h"
#include "Cemu/FileCache/FileCache.h"
#include "Cafe/TitleList/TitleList.h"
#include "Cafe/TitleList/TitleInfo.h"
#include "Cafe/Filesystem/fsc.h"
#include "Cafe/TitleList/TitleConverter.h"
#include "Cafe/TitleList/GameInfo.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteOverlay.h"
#include "Cafe/OS/libs/h264_avc/h264dec.h"
#include "Cafe/HW/Espresso/Const.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/Latte/Core/LatteGpuWake.h"
#include "Cafe/HW/Latte/Core/LatteTiming.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#ifdef ENABLE_OPENGL
#include "Cafe/HW/Latte/Renderer/OpenGL/OpenGLRenderer.h"
#endif
#ifdef ENABLE_VULKAN
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineStableCache.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "libretro_vulkan.h"
#include "libretro/LibretroVkDevice.h"
#endif

#include "audio/IAudioAPI.h"
#include "input/InputManager.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WiimoteController.h"
#include "input/emulated/ProController.h"
#include "input/emulated/ClassicController.h"
#include "input/api/Libretro/LibretroController.h"

#include "Common/ExceptionHandler/ExceptionHandler.h"
#include "Common/cpu_features.h"
#include "Common/FileStream.h"
#include "util/helpers/FixedQueue.h"
#include "util/helpers/MpscList.h"
#include "util/helpers/RcuCell.h"
#include "util/helpers/MappedFile.h"
#include <vfs/vfs_hybrid.h>

#include "util/crypto/aes128.h"
#include "util/helpers/helpers.h"
#include "util/helpers/SeqlockValue.h"
#include "util/helpers/mailbox.h"
#include "ControllerAudioInterface.h"
#include "JoypadIdCount.h"
#include "AccessoryInterface.h"
#include "Cafe/OS/libs/nsyshid/Skylander.h"
#include "Cafe/OS/libs/nsyshid/Infinity.h"
#include "Cafe/OS/libs/nsyshid/Dimensions.h"

#include "Cafe/Filesystem/FST/FST.h"
#include "Cafe/Filesystem/FST/KeyCache.h"

#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Cafe/GameProfile/GameProfile.h"

#include "interface/WindowSystem.h"

#include "LibretroAudioAPI.h"
#include "libretro_addon_titles.h"
#include "Cafe/Filesystem/ZArchiveVFS.h"

#include "Cafe/HW/MMU/MMU.h"
#include "LibretroVkQueue.h"
#include "libretro_core_options.h"

#include <mutex>
#include "input/motion/MotionHandler.h"
#include <condition_variable>
#include <atomic>
#include <rthreads/retro_eventcount.h>

// GL entry points come from the frontend, which owns the context. No wgl, glX,
// egl or CGL anywhere in the core: making a context current, sharing one,
// swapping - all of that is the frontend's (libretro's HW render interface).
#ifdef ENABLE_OPENGL
static void* cemu_gl_get_proc(const char* name);
#endif

// ============================================================================
// CafeSystem implementation for libretro
// ============================================================================

static std::atomic<bool> s_ppc_process_exited{false};
// Another title the emulated process asked for (OSLaunchTitle and the like),
// 0 for none: stopped and started by retro_run, as a reset is
static std::atomic<uint64> s_title_launch_requested{0};

class LibretroSystemImplementation : public CafeSystem::SystemImplementation
{
public:
	void CafeRecreateCanvas() override
	{
		// In libretro, the canvas is managed by the frontend - nothing to do
	}

	void CafePPCProcessExit() override
	{
		// Called on the emulated PPC thread - only record it here and let
		// retro_run ask the frontend to unload us, the same reason upstream's
		// wx frontend queues an event instead of acting directly.
		s_ppc_process_exited.store(true, std::memory_order_release);
	}

	void CafeLaunchTitle(uint64 titleId) override
	{
		// The same: recorded on the PPC thread, done by retro_run, the one
		// thread every start and stop of a title happens on
		s_title_launch_requested.store(titleId, std::memory_order_release);
	}
};

static LibretroSystemImplementation s_systemImpl;

// ============================================================================
// Globals
// ============================================================================

#ifndef RETRO_ENVIRONMENT_GET_AUDIO_SAMPLE_BATCH_MULTI
// RetroArch's multi-channel audio (master since 10.9.2026)
#define RETRO_ENVIRONMENT_GET_AUDIO_SAMPLE_BATCH_MULTI (94 | RETRO_ENVIRONMENT_EXPERIMENTAL)
typedef size_t (RETRO_CALLCONV *retro_audio_sample_batch_multi_int16_t)(
	const int16_t* data, size_t frames, unsigned channels, unsigned layout);
typedef size_t (RETRO_CALLCONV *retro_audio_sample_batch_multi_float_t)(
	const float* data, size_t frames, unsigned channels, unsigned layout);
struct retro_audio_sample_multi_callback
{
	retro_audio_sample_batch_multi_int16_t batch_int16;
	retro_audio_sample_batch_multi_float_t batch_float;
};
#endif
static retro_environment_t environ_cb = nullptr;

// Defined further down, beside the cheat entry points they exist for.
static void libretro_publish_memory_maps();
static void libretro_clear_memory_maps();
static retro_video_refresh_t video_cb = nullptr;
static retro_audio_sample_batch_t audio_batch_cb = nullptr;
static retro_input_poll_t input_poll_cb = nullptr;
static retro_input_state_t input_state_cb = nullptr;
static retro_log_printf_t log_cb = nullptr;

// Every line this core sends the frontend used to be written the same way: a
// guard on the pointer, then the call, then the same "Cemu: " prefix inside the
// format string. That was 77 guards around 86 calls, so it is one function now.
// The format is checked at every call site as before.
#ifdef __GNUC__
__attribute__((format(printf, 2, 3)))
#endif
static void libretro_log(enum retro_log_level level, const char* fmt, ...)
{
	if (!log_cb)
		return;

	char text[1024];
	va_list args;
	va_start(args, fmt);
	vsnprintf(text, sizeof text, fmt, args);
	va_end(args);

	log_cb(level, "Cemu: %s", text);
}

// Cemu's log, handed to the frontend instead of to a file. Installed only while
// log.txt is switched off: with both on, every line would be written twice, and
// with both off - the frontend's own log file is a setting too - a run touches
// the disk for logging not at all.
class LibretroLogSink : public LoggingCallbacks
{
public:
	void Log(std::string_view filter, std::string_view message) override
	{
		if (!log_cb)
			return;
		if (filter.empty())
			log_cb(RETRO_LOG_INFO, "CEMU %.*s\n", (int)message.size(), message.data());
		else
			log_cb(RETRO_LOG_INFO, "CEMU [%.*s] %.*s\n", (int)filter.size(), filter.data(),
				(int)message.size(), message.data());
	}

	void Log(std::string_view filter, std::wstring_view message) override
	{
		// Every caller of the wide overload formats ASCII; anything else is
		// written as a question mark rather than as broken bytes.
		std::string narrow;
		narrow.reserve(message.size());
		for (wchar_t c : message)
			narrow.push_back((c > 0 && c < 128) ? (char)c : '?');
		Log(filter, narrow);
	}
};
static LibretroLogSink s_log_sink;
static bool s_log_sink_installed = false;

// Both sides of the switch in one place, so the installed state and the file
// cannot disagree.
static void libretro_set_log_to_file(bool toFile)
{
	cemuLog_setFileLoggingEnabled(toFile);
	if (toFile == !s_log_sink_installed)
		return;
	if (toFile)
	{
		cemuLog_clearCallbacks();
		s_log_sink_installed = false;
	}
	else
	{
		cemuLog_setCallbacks(&s_log_sink);
		s_log_sink_installed = true;
	}
}

// ============================================================================
// Ending the process on purpose
// ============================================================================

/*	One caller, and the reasoning here rather than at it.

	Everything else that ends a run now waits by joining, the way the emulator
	does: the scheduler's threads, the GPU thread, each IOSU service. A thread
	that is told to stop is expected to stop, and a deadline on that only
	invents a failure mode - so the three that used to end the process here are
	gone, and so are their timeouts.

	The deprecated IOSU ioctl workers are the exception, and it is upstream that
	makes them one: they are detached and no handle is kept, which is a decision
	to leak them rather than let them hold a shutdown up. A detached thread
	cannot be joined, so there is no unbounded wait to convert this into - only
	a flag, and a flag that never clears is a frontend that never comes back.

	What makes the timeout the better answer here rather than leaking them: they
	are still answering ioctls for a title that has ended, one of which is the
	save-data path, and the next run reads the same files. An orphan writing a
	save while a new title reads it is worse than a process that stops and says
	which worker would not leave.

	What happens after abort(): SIGABRT lands in the handler this core installs
	for the whole process (ExceptionHandler_Init, by way of CemuCommonInit),
	which writes log.txt and then hands the signal to the handler there was
	before (ExceptionHandler_HandCrashesToPrevious) - so there is a log ending
	in the line below, and the system's crash report (Android's tombstone).
*/
[[noreturn]] static void libretro_fail_fast(const char* tag, const std::string& what)
{
	// The log first and flushed, because the whole value of stopping here is
	// the line that says why.
	cemuLog_log(LogType::Force, "[{}] {}", tag, what);
	cemuLog_waitForFlush();
	std::abort();
}

// A wait on the frontend's thread for the GPU to get somewhere, by the
// deadline at the latest. With the GPU on a cothread of this thread, waiting is
// running it; with a thread of its own, it is sleeping until the thread says it
// got there (LatteGpuWake: reaching the pause gate, parking there, finishing a
// handover and leaving all notify), not a millisecond at a time.
template<typename TPred>
static void libretro_gpu_wait_until(TPred pred, std::chrono::steady_clock::time_point deadline)
{
	if (Latte_IsGpuCothread())
	{
		while (!pred() && std::chrono::steady_clock::now() < deadline)
			Latte_ServeGpu();
	}
	else
		LatteGpuWake_WaitUntil(pred, deadline);
}

// Runs on: the frontend's thread, in context_destroy. Says what went wrong and
// lets the close carry on. This used to end the process, on the grounds that a
// context going away with the core's objects still on it leaves them for the
// next run - but the next run does not inherit them any more: the renderer is
// deleted on the way out either by the GPU thread's own exit or by the unload
// below, and the frontend is told the context is gone, so everything that would
// have drawn on it stops. Ending RetroArch over a thread that answered late is
// the worse of the two.
// Runs on: the frontend's thread, in context_destroy. The GPU thread is not at
// the gate because it is leaving instead - a close sets the stop signal, and a
// thread that reads it takes its own way out, which ends in the same teardown
// this was waiting for. So wait for that one: everything it frees belongs to
// the device the frontend destroys the moment this callback returns, and the
// price of returning early is a renderer destroyed afterwards - vkDestroy on a
// dead device, which on Mali is an abort inside the driver, with the close
// hanging half a minute first while the same driver's threads are asked to
// finish work for a device that has gone.
//
// The budget is the teardown's own: ten seconds, the same as for a parked
// thread, because it is the same work.
static bool libretro_wait_for_gpu_handover(const char* what)
{
	if (!Latte_IsGpuHandingContextBack())
		return false;
	cemuLog_log(LogType::Force, "[LatteThread] {}, and it is handing the graphics context back on its way out - waiting for that", what);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	libretro_gpu_wait_until([] { return !Latte_IsGpuHandingContextBack(); }, deadline);
	if (Latte_IsGpuHandingContextBack())
		cemuLog_log(LogType::Force, "[LatteThread] ten seconds in and the handover is still going; the context goes anyway");
	else
		cemuLog_log(LogType::Force, "[LatteThread] the handover finished before the context went");
	return true;
}

static void libretro_gpu_thread_late(const char* what)
{
	cemuLog_log(LogType::Force, "[LatteThread] {} (phase: {}). Carrying on without the handover; the renderer "
		"goes with the unload instead.", what, Latte_GetThreadPhase());
	libretro_log(RETRO_LOG_WARN, "%s\n", what);
}

static std::atomic_bool s_game_loaded{false};   // read by the GPU thread at the frame gate
static bool s_initialized = false;
static bool s_emu_initialized = false;
// CemuCommonInit() has run at least once, so the IOSU services exist and can
// be stopped. Never cleared: they are started once per process, not per title.
static bool s_cafe_system_initialized = false;
// Set when libretro_stop_system_services has taken the deprecated IOSU workers
// down. It is not the end of the road it looks like: the frontend deinitialises
// this core when content is closed and initialises it again for the next one,
// so the next load has to put them back.
static bool s_system_services_stopped = false;

// Converting a title to .wua instead of running it. A conversion is minutes of
// work over the whole title, so it runs on its own thread and retro_run reports
// where it is - the frontend keeps its menu, and the core never boots.
// The frame handed to the frontend while converting: black, at the geometry the
// core declared, and only there because a frontend expects a core that returns
// from retro_run to have drawn something.
static std::atomic_bool s_convert_mode{false};
static std::atomic_bool s_convert_cancel{false};
static std::atomic_bool s_convert_finished{false};
static std::thread s_convert_thread;
// Where the conversion has got to: set by its thread, read by retro_run, with
// no lock (a fresh copy replaces the last). A progress of -1 means "no figure
// to show": the frontend draws an indeterminate bar for it, which is what
// counting files and the final message want.
struct LibretroConvertStatus
{
	std::string text;
	int progress = -1;
};
static RcuCell<LibretroConvertStatus> s_convert_status;
static std::unique_ptr<GameInfo2> s_convert_game_info;

// Where a conversion is allowed to write. The frontend decides that - on
// Android it is a set of SAF trees rather than anything open() would take - so
// the destinations are collected from it once the content is known, and only
// those that pass every precondition are offered. Empty means the conversion
// options have nothing to act on and are hidden; the reason is what their help
// text says instead.
struct LibretroWuaDestination
{
	std::string path;
	std::string label;
};
static std::vector<LibretroWuaDestination> s_wua_destinations;
static std::string s_wua_unavailable_reason;
// Why Start Conversion to WUA is offered, as its help text says (sco8487): the
// title alone, the title with its installed update and DLC, or a .wua that
// lacks an installed update or DLC (or has an older one).
static std::string s_wua_convert_help;
// Set as soon as a Vulkan/OpenGL device or renderer has been created, i.e. as soon as
// normal C++ static-destructor teardown of this DLL becomes unsafe (see retro_unload_game /
// retro_deinit). This is intentionally separate from s_emu_initialized/s_game_loaded, which
// are only set once the whole title has finished loading - a load failure that happens after
// the GPU context is created but before that point would otherwise leave retro_unload_game
// with nothing to tear down, and the renderer behind.
static std::atomic_bool s_gpu_context_created{false};
static std::string s_game_path;


// Render Ahead (cemu_render_ahead): the GPU thread is let into the next frame
// at the end of retro_run rather than at its start.
static bool s_render_ahead = false;

// Frame gate.
//
// RetroArch pauses a core by not calling retro_run, but this emulator runs on
// its own threads, so that alone stops nothing: the title keeps running and the
// audio keeps playing while the frontend sits in its menu (#12). The gate turns
// "the frontend stopped calling us" into "the emulator stopped": retro_run hands
// out one token per call and the GPU thread takes one at each swap, so the
// emulator advances exactly as often as it is asked to - which is also what lets
// fast-forward and frame stepping mean anything.
//
// No timeout on the wait: a gate that lets a frame through on its own would put
// the core back in charge of its own speed, which is the thing being fixed. What
// keeps that from hanging a shutdown is libretro_frame_gate_release, called
// before anything waits for the GPU thread to stop.
//
// No lock either. The state is atomics; a waiter parks on s_gate_wake, an
// eventcount, and whoever changes the state notifies it after the change - so
// a waiter that saw the old state is either woken or sees the new one when it
// checks again before sleeping.
static retro_eventcount_t s_gate_wake;
extern retro_eventcount_t s_frame_wake;
static std::atomic<unsigned> s_gate_tokens{1};    // one, so the first frame does not wait
static std::atomic_bool s_gate_released{false};  // shutting down: nothing waits any more

// The emulated cores run while the guest's time has not reached the end of
// the frame the frontend asked for (PPCTimerClock.h): retro_run raises it a
// frame at a time, so they stand still once the frontend stops calling -
// pausing is retro_run not coming - and the time and they move together,
// fast-forwarded, slowed down or a frame at a time, as the frontend calls.
// The GPU thread's own token paces the frames it hands over.

// The eventcounts the gate and the frame handoff park on, brought up once for
// the life of the process: the threads that wait on them come and go with each
// title, and freeing one under such a thread is the only way they could fail.
static bool libretro_wake_init()
{
	static const bool s_ok = [] {
		return retro_eventcount_init(&s_gate_wake) && retro_eventcount_init(&s_frame_wake);
	}();
	return s_ok;
}

// Parks the calling thread until pred() holds. Every change that can make it
// hold is followed by a notify of the same eventcount.
template<typename TPred>
static void libretro_wait_until(retro_eventcount_t* ec, TPred pred)
{
	for (;;)
	{
		if (pred())
			return;
		const int key = retro_eventcount_prepare_wait(ec);
		if (pred())
		{
			retro_eventcount_cancel_wait(ec);
			return;
		}
		retro_eventcount_commit_wait(ec, key);
	}
}

// Nonzero while something outside the frame loop needs the emulator to keep
// moving: the frame gate parks threads, and a handshake that waits for one of
// those threads to arrive somewhere would otherwise wait forever (see
// libretro_context_destroy). A counter, not a flag, so overlapping holders
// cannot open the gate for each other.
static std::atomic<unsigned> s_gate_hold_open{0};

// GPU thread, at a swap.
//
// Not before a title is running: loading one blocks inside retro_load_game
// waiting for the GPU thread, and the GPU thread swaps while it gets there -
// so a gate that holds it then is holding it against a retro_run that cannot
// be called yet, and the load never finishes. Boot swaps go straight through.

// Where a frame's time goes (cemu_log_audio): the GPU thread's wait for a
// token at the swap, and retro_run's own phases, reported once a second.
static std::atomic<uint64_t> s_prof_gate_wait_us{0};
static std::atomic<uint64_t> s_prof_frames_ready{0};

void libretro_frame_gate_wait()
{
	if (!s_game_loaded || Latte_IsOnGpuCothread())
		return;
	const auto waitStart = std::chrono::steady_clock::now();
	struct AddWait
	{
		std::chrono::steady_clock::time_point start;
		~AddWait()
		{
			s_prof_gate_wait_us.fetch_add(std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - start).count(), std::memory_order_relaxed);
		}
	} addWait{waitStart};
	// The frame is delivered; this thread waits for the next token.
	libretro_wait_until(&s_gate_wake, [] {
		return s_gate_tokens.load(std::memory_order_acquire) > 0 ||
			s_gate_released.load(std::memory_order_acquire) ||
			s_gate_hold_open.load(std::memory_order_acquire) != 0;
	});
	// Take the token if there is one. Only this thread takes; a grant racing
	// with this sets it back to one, which is the cap anyway.
	unsigned tokens = s_gate_tokens.load(std::memory_order_acquire);
	while (tokens > 0 && !s_gate_tokens.compare_exchange_weak(tokens, tokens - 1, std::memory_order_acq_rel))
		;
}

// Runs on: the emulated CPU threads and the GPU thread - everything that is
// not the frame-pacing GPU swap itself: the emulated cores from the scheduler's
// idle loop, and the GPU command processor at a command boundary. Neither may consume tokens - they come round many times
// per frame - but neither may keep running once the frontend has stopped
// calling retro_run. The command
// processor has to be in here too: parked cores submit nothing, so a command
// loop left running would spin on an empty ring instead of standing still.
void libretro_frame_window_wait()
{
	// A GPU on a cothread only runs while retro_run is running it: there is no
	// window to keep it out of.
	if (!s_game_loaded || Latte_IsOnGpuCothread())
		return;
	// This runs on every pass of the scheduler's idle loop - millions a
	// second on the main core now that the cores are not parked between
	// frames - and the GPU command processor takes it at every command. When
	// it took a mutex on each of those, the idle loop held it nearly all the
	// time and the GPU thread queued behind it at every command: 60 fps fell to
	// 15. Open, it costs a few atomic loads and a clock read.
	auto open = [] {
		return !PPCTimer_isAtCap() ||
			s_gate_released.load(std::memory_order_acquire) ||
			s_gate_hold_open.load(std::memory_order_acquire) != 0;
	};
	if (open())
		return;
	// The time only ever turns this from true to false; the way back is a
	// grant, a hold or a release, each of which notifies after it changes the
	// state.
	libretro_wait_until(&s_gate_wake, open);
}

// Lets the emulator run outside a frame for as long as the hold is held. For
// handshakes that need a parked thread to reach a particular point in its own
// loop - which it cannot do while the gate is holding it there.
//
// Runs on: the frontend's thread, from the libretro callbacks.
void libretro_frame_gate_hold_open(bool hold)
{
	if (hold)
	{
		s_gate_hold_open.fetch_add(1, std::memory_order_acq_rel);
		// and the guest's time with it: a handshake may wait on a thread that
		// waits on an alarm. The next grant gives it a frame's end again.
		PPCTimer_setCap(~0ull);
	}
	else
	{
		unsigned held = s_gate_hold_open.load(std::memory_order_acquire);
		while (held > 0 && !s_gate_hold_open.compare_exchange_weak(held, held - 1, std::memory_order_acq_rel))
			;
	}
	retro_eventcount_notify(&s_gate_wake);
}

// The rate retro_run is reported to come at: each retro_run lets the game
// render one frame and carries one frame's worth of audio.
static double s_output_fps = 60.0;

uint64 LatteTiming_GuestVSyncPeriod();
uint64 LatteTiming_NextGuestVSync();

// retro_run. Capped at one: a frontend that ran ahead must not build up credit
// it can spend later, or the emulator would sprint after every menu visit.
// And a frame more of the guest's time: the cap a frame period on from where
// the last one ended, no more than two ahead of the time itself - a title
// slower than the frontend's calls does not bank time to spend in a burst
// once it catches up.
static void libretro_frame_gate_grant()
{
	s_gate_tokens.store(1, std::memory_order_release);
	if (s_game_loaded && !s_gate_released.load(std::memory_order_acquire) &&
		s_gate_hold_open.load(std::memory_order_acquire) == 0)
	{
		// whole vsyncs, as many as the title's rate takes (two at 30 fps), the
		// window ending just past one so its flip falls inside the frame
		const uint64 vsync = LatteTiming_GuestVSyncPeriod();
		const double perFrame = (double)Espresso::CORE_CLOCK / (double)vsync / s_output_fps;
		const uint64 period = vsync * (uint64)std::max<long>(1, std::lround(perFrame));
		const uint64 now = PPCTimer_getFromRDTSC();
		const uint64 cap = PPCTimer_getCap();
		const uint64 nextVSync = LatteTiming_NextGuestVSync();
		const uint64 first = (nextVSync > now ? nextVSync : now + period) + 1;
		if (cap == ~0ull)
			PPCTimer_setCap(first);
		else if (cap + period <= now + 2 * period)
			PPCTimer_setCap(cap + period); // a title still short of its cap keeps it
	}
	retro_eventcount_notify(&s_gate_wake);
}

// Shutdown, and any other point where waiting for a token would be waiting for
// a frontend that is not coming back.
void libretro_frame_gate_release()
{
	s_gate_released.store(true, std::memory_order_release);
	PPCTimer_setCap(~0ull);
	retro_eventcount_notify(&s_gate_wake);
}

// Frame synchronization: a flag and an eventcount retro_run parks on
retro_eventcount_t s_frame_wake;
std::atomic_bool s_frame_ready{false};

// The GPU thread telling retro_run that the frame is done. The flag and then
// the notify, both of which matter: retro_run waits on s_frame_wake with a
// 33 ms timeout, so a flag set without waking it is a frame that arrives when
// the timeout expires rather than when it is ready - 30 fps out of a 60 fps
// title. The Vulkan renderer used to store the flag on its own and did exactly
// that, while the OpenGL path signalled properly, which is why one was half the
// speed of the other.
// Frames the title finished, for the Show Game FPS option. Not
// s_prof_frames_ready, which the profiling log resets on its own schedule.
static std::atomic<uint32_t> s_game_frames{0};
static bool s_show_game_fps = false;


static const char* libretro_get_option_value(const char* key);

// The rate the title presents at: the vsync rate - 60, as on the Wii U,
// unless an active graphic pack sets another (an FPS++ preset at 120, say) -
// divided by the swap interval the title asks for with GX2SetSwapInterval, so
// a 30 fps title (interval 2) is reported as 30. Reported as 60 instead, every
// other retro_run waited out its 12 ms for a frame that was never coming and
// showed the last one again, and the frames that did come had 12 ms where the
// title gives itself 33 (NNshi). This used to be the Frame Rate option's Auto,
// beside fixed rates that only had to match such a pack by hand; NNshi and sco
// agreed the title's own rate is the only one that makes sense, so it is the
// behaviour now and the option is gone.
static double libretro_wanted_fps()
{
	sint32 frequency = 0;
	double fps = LatteTiming_getCustomVsyncFrequency(frequency) && frequency > 0 ? (double)frequency : 60.0;
	// 0 is vsync off, which Cemu flips on every vsync anyway. The shared area
	// is the running title's, so only while one runs.
	if (s_game_loaded && LatteGPUState.sharedArea)
	{
		const uint32 interval = std::min<uint32>(uint32(LatteGPUState.sharedArea->swapInterval), 4);
		if (interval > 1)
			fps /= interval;
	}
	return fps;
}

static void libretro_publish_frame_screens(uint32_t width, uint32_t height);

// The GPU thread's frame of width x height is ready for retro_run
void libretro_signal_frame_ready(uint32_t width, uint32_t height)
{
	libretro_publish_frame_screens(width, height);
	s_prof_frames_ready.fetch_add(1, std::memory_order_relaxed);
	s_game_frames.fetch_add(1, std::memory_order_relaxed);
	s_frame_ready.store(true, std::memory_order_release);
	retro_eventcount_notify(&s_frame_wake);
}
static std::atomic_bool s_shutting_down{false};
// Set by the first retro_run that runs the startup handshake. A launch that
// fails is not tried again - see the handshake for why.
static bool s_launch_attempted = false;
// Set by retro_reset, read by retro_run: both halves of a reset - the stop and
// the start - belong to retro_run's thread, whatever thread asked for it.
static std::atomic_bool s_reset_requested{false};
// Whether audio may still be handed to the frontend. Cleared as unload starts
// and set again when a title is loaded.
static std::atomic_bool s_audio_submission_allowed{true};

// Audio Thread (cemu_audio_thread): RetroArch calls this on its audio thread
// whenever it wants audio, and set_state when that thread starts or stops
// (a paused frontend). What was buffered across a pause is dropped, so it
// does not play late.
static std::atomic_bool s_audio_thread_active{false};
static void RETRO_CALLCONV libretro_audio_thread_pull()
{
	if (!s_audio_thread_active.load(std::memory_order_relaxed))
		return;
	const size_t sent = LibretroAudioAPI::PullAudio(512);
	if (sent == 0)
	{
		// Nothing given: a frontend may call again at once, so wait - up to
		// the millisecond this used to sleep, but no longer than it takes AX
		// to feed the ring (or the thread to be stopped), so the first block
		// after a gap goes out as it arrives rather than up to a millisecond
		// later. A frontend that refused what there was gets the full bound.
		LibretroAudioAPI::WaitForFeed(LibretroAudioAPI::LastPullRefused(), s_audio_thread_active,
			std::chrono::milliseconds(1));
	}
}
static void RETRO_CALLCONV libretro_audio_thread_state(bool enabled)
{
	if (enabled && !s_audio_thread_active.load(std::memory_order_relaxed))
		LibretroAudioAPI::DropBuffered();
	s_audio_thread_active.store(enabled, std::memory_order_relaxed);
	if (!enabled)
		LibretroAudioAPI::WakeFeedWaiter(); // a stop is not kept waiting
}

// The size the picture is handed over at when nothing has said otherwise
static constexpr uint32_t SCREEN_WIDTH = 1280;
static constexpr uint32_t SCREEN_HEIGHT = 720;
// The finished picture: the backbuffer it was drawn into and its size, set by
// the GPU at a swap and read by retro_run. Both run on the frontend's thread
// (the GPU as its cothread), one after the other, so nothing guards them.
static unsigned int s_gl_frame_fbo = 0;
static uint32_t s_gl_frame_width = SCREEN_WIDTH, s_gl_frame_height = SCREEN_HEIGHT;
// The size of the frame retro_run presented last, which is what the frontend
// is told.
static uint32_t s_gl_shown_width = SCREEN_WIDTH, s_gl_shown_height = SCREEN_HEIGHT;
static bool s_use_hw_render = false;
static bool s_hw_render_initialized = false;

enum class SelectedGraphicsAPI { OpenGL, Vulkan };
static SelectedGraphicsAPI s_graphics_api = SelectedGraphicsAPI::OpenGL;

// DRC layout state is shared with VulkanRenderer via LibretroDRC.h.
#include "LibretroDRC.h"
#include "libretro_mic.h"
std::atomic<uint32> g_libretroScreenState{(uint32)LibretroScreenLayout::Tv};

// One writer thread: retro_run's, which also takes the options
static void libretro_set_screen_state(uint32 clear, uint32 set)
{
	const uint32 state = g_libretroScreenState.load(std::memory_order_relaxed);
	g_libretroScreenState.store((state & ~clear) | set, std::memory_order_relaxed);
}

static uint32 s_present_clears = 0;

uint32 LibretroDRC_PresentClears()
{
	return s_present_clears;
}

void LibretroDRC_NotePresentClear()
{
	s_present_clears++;
}

// A width and a height in one word, so a reader never gets one without the
// other
static constexpr uint32_t libretro_pack_size(uint32_t width, uint32_t height)
{
	return (width << 16) | (height & 0xFFFFu);
}

static constexpr uint32_t libretro_size_width(uint32_t size)
{
	return size >> 16;
}

static constexpr uint32_t libretro_size_height(uint32_t size)
{
	return size & 0xFFFFu;
}

// The size of the picture handed to the frontend. With Vulkan it follows the
// internal resolution option, so a title rendered at 1440p or 4K reaches the
// screen at that size rather than scaled down into 1280x720 (NNshi); it is
// taken when the renderer's presentation image is made, and a change of the
// option takes effect for the output at the next content load, as the GPU
// thread draws into that image the whole time. The OpenGL path follows the TV
// picture instead (libretro_gl_picture_size). With the GamePad Screen layout
// both follow the GamePad picture, and with Both Screens both pictures, packed.
static uint32_t s_out_width = SCREEN_WIDTH, s_out_height = SCREEN_HEIGHT;
static bool s_out_size_taken = false;
static uint32_t s_wanted_out_width = SCREEN_WIDTH, s_wanted_out_height = SCREEN_HEIGHT;
// The size the TV picture starts at, the one above that applies, for the GPU
// thread (libretro_screen_size, LibretroDRC_DefaultOutputSize). Left alone at
// unload, while the GPU thread may still draw.
static std::atomic<uint32_t> s_tv_start_size{libretro_pack_size(SCREEN_WIDTH, SCREEN_HEIGHT)};

static void libretro_publish_tv_start_size()
{
	s_tv_start_size.store(s_out_size_taken ? libretro_pack_size(s_out_width, s_out_height)
		: libretro_pack_size(s_wanted_out_width, s_wanted_out_height), std::memory_order_relaxed);
}

// Before the presentation image exists - retro_get_system_av_info comes first -
// the size is the one the option asks for.
static uint32_t libretro_out_width();
static uint32_t libretro_out_height();

// Once the presentation image exists, its size is the output size: the
// renderer resizes it to what a resolution graphic pack renders the TV picture
// at, to the GamePad picture with the GamePad Screen layout, or to both packed
// with Both Screens (VulkanRenderer::UpdatePresentationImageSize).
static uint32_t libretro_out_width()
{
	if (s_graphics_api != SelectedGraphicsAPI::Vulkan) return s_gl_shown_width;
#ifdef ENABLE_VULKAN
	if (auto* vk = g_renderer && g_renderer->GetType() == RendererAPI::Vulkan ? VulkanRenderer::GetInstance() : nullptr; vk && vk->m_presentWidth)
		return vk->m_presentWidth;
#endif
	return s_out_size_taken ? s_out_width : s_wanted_out_width;
}

static uint32_t libretro_out_height()
{
	if (s_graphics_api != SelectedGraphicsAPI::Vulkan) return s_gl_shown_height;
#ifdef ENABLE_VULKAN
	if (auto* vk = g_renderer && g_renderer->GetType() == RendererAPI::Vulkan ? VulkanRenderer::GetInstance() : nullptr; vk && vk->m_presentHeight)
		return vk->m_presentHeight;
#endif
	return s_out_size_taken ? s_out_height : s_wanted_out_height;
}

// Tells the frontend when the output size changes, e.g. when a resolution
// pack's size takes over from the core option's, and when its aspect does:
// the GPU thread resizes the presentation image before it signals the first
// frame drawn at the new size, so a run can see Both Screens' packed size
// while the last frame signalled still says one 16:9 screen, and the aspect
// that goes with the size follows a run later.
static uint32_t s_reported_out_width = 0, s_reported_out_height = 0; // what the frontend was last told
static float s_reported_out_aspect = 0.0f;
// The largest frame the frontend was told to expect. 4x 720p covers every
// Internal Resolution step of a 720p game, but 3x of a 1080p game (5760x3240)
// or a big resolution pack goes past it, and SET_GEOMETRY must not exceed the
// max: then the max grows through SET_SYSTEM_AV_INFO. Both Screens' packing at
// the Internal Resolution asked for is made room for from the start
// (retro_get_system_av_info).
static uint32_t s_max_out_width = SCREEN_WIDTH * 4, s_max_out_height = SCREEN_HEIGHT * 4;

// What the last frame signalled shows, for the map that describes it and its
// aspect: published by the GPU thread with the frame
// (libretro_publish_frame_screens), read by retro_run before it hands the
// frame over. Through a SeqlockValue: rendering ahead, the GPU thread
// publishes the next frame's while retro_run reads.
static SeqlockValue<LibretroFrameScreens> s_frame_screens;

// The display aspect of a frame of width x height: 16:9, the TV's and the
// GamePad's, except for a frame of Both Screens, which holds the two 16:9
// pictures one under the other and is as wide as its pixels. From what the
// frame was drawn with, not the layout chosen since.
static float libretro_out_aspect(uint32_t width, uint32_t height)
{
	const LibretroFrameScreens frame = s_frame_screens.Load();
	if (frame.count == 2 && frame.width == width && frame.height == height && height)
		return (float)width / (float)height;
	return 16.0f / 9.0f;
}

static void libretro_report_out_size()
{
	const uint32_t width = libretro_out_width(), height = libretro_out_height();
	const float aspect = libretro_out_aspect(width, height);
	if (width == s_reported_out_width && height == s_reported_out_height && aspect == s_reported_out_aspect)
		return;
	if (width > s_max_out_width || height > s_max_out_height)
	{
		s_max_out_width = std::max<uint32_t>(s_max_out_width, width);
		s_max_out_height = std::max<uint32_t>(s_max_out_height, height);
		retro_system_av_info av{};
		retro_get_system_av_info(&av);
		environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &av);
		libretro_log(RETRO_LOG_INFO, "output is now %ux%u (max raised to %ux%u)\n", width, height, s_max_out_width, s_max_out_height);
		return;
	}
	s_reported_out_width = width;
	s_reported_out_height = height;
	s_reported_out_aspect = aspect;
	retro_game_geometry geometry{};
	geometry.base_width = width;
	geometry.base_height = height;
	geometry.max_width = s_max_out_width;
	geometry.max_height = s_max_out_height;
	geometry.aspect_ratio = aspect;
	environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
	libretro_log(RETRO_LOG_INFO, "output is now %ux%u, aspect %.3f\n", width, height, aspect);
}

#ifdef ENABLE_OPENGL
// OpenGL draws the finished picture into a backbuffer the size of the window,
// which was fixed at 1280x720: a resolution pack rendered the game at 1440p and
// the result was then scaled down into 720p before it reached the frontend
// (NNshi, Fast Racing Neo). Called by OpenGLRenderer::DrawBackbufferQuad with
// the size the TV picture is rendered at; while a resolution pack or the
// internal resolution option resizes it, the window - and with it the
// backbuffer and the frame handed over - takes that size, as Vulkan's
// presentation image does (VulkanRenderer::UpdatePresentationImageSize). With
// the GamePad Screen layout it is called with the GamePad picture's size
// instead, which the frame then always takes (NNshi: 854x480, not 1280x720).
// With Both Screens it is called with each picture's size, and the frame takes
// both, packed (LibretroDRC_PackedSize).
void libretro_gl_picture_size(int width, int height, bool padView)
{
	extern float g_libretroRenderScale;
	extern bool LatteTexture_graphicPackSetsResolution();
	int w = SCREEN_WIDTH, h = SCREEN_HEIGHT;
	if ((padView || LatteTexture_graphicPackSetsResolution() || g_libretroRenderScale != 1.0f) &&
		width >= 16 && height >= 16 && width <= 8192 && height <= 8192)
	{
		w = width;
		h = height;
	}
	// Both Screens: the backbuffer holds both pictures, one under the other,
	// within the same bound
	if (LibretroDRC_Layout() == LibretroScreenLayout::BothScreens)
	{
		LibretroDRC_NoteScreenSize(padView, (uint32)w, (uint32)h);
		uint32 packedW, packedH;
		LibretroDRC_PackedSize(packedW, packedH);
		if (packedW > 8192 || packedH > 8192)
			return;
		w = (int)packedW;
		h = (int)packedH;
	}
	auto& windowInfo = WindowSystem::GetWindowInfo();
	if (windowInfo.phys_width == w && windowInfo.phys_height == h)
		return;
	cemuLog_log(LogType::Force, "[libretro] the {} picture is rendered at {}x{}; handing over {}x{}", padView ? "GamePad" : "TV", width, height, w, h);
	windowInfo.width = w;
	windowInfo.height = h;
	windowInfo.phys_width = w;
	windowInfo.phys_height = h;
}
#endif

#include "LibretroGraphicPacks.h"

// Screen layouts, in the shape melonDS DS uses: a handful of configured
// layouts and one button that steps through them. The count and the layout in
// each slot come from the core options; the slot the core is on does not - it
// always starts at the first one.
static constexpr unsigned kMaxScreenLayouts = 5;
static LibretroScreenLayout s_screen_layouts[kMaxScreenLayouts] = {
	LibretroScreenLayout::Tv,
	LibretroScreenLayout::GamePad,
	LibretroScreenLayout::SideBySide,
	LibretroScreenLayout::TopBottom,
	LibretroScreenLayout::PictureInPicture,
};
static unsigned s_screen_layout_count = 2;
static unsigned s_screen_layout_index = 0;

// What steps to the next layout. Nothing by default: a Wii U GamePad needs
// every button a RetroPad has, so which one - if any - to give up is the
// user's decision, per game.
enum class LibretroLayoutButton
{
	None,
	// Select together with a stick click. A title can use either on its own, so
	// neither is offered alone: a shortcut that fires on one button is a
	// shortcut that fires while the title is being played.
	SelectL3,
	SelectR3,
	// Every shoulder, trigger and stick click at once. Nothing asks for six of
	// those together, which is the point: it can be the default without taking
	// anything away from a title, and an overlay can carry it as one button.
	AllShoulders,
	// Tab on the keyboard, which is the same list because it is the same
	// setting: one shortcut, on a pad or on a key, never both. A frontend
	// overlay can send it without spending a RetroPad button on it, which is
	// how the Nintendo DS cores let an overlay switch layouts.
	KeyTab,
};
static LibretroLayoutButton s_next_layout_button = LibretroLayoutButton::None;
static bool s_next_layout_button_held = false;
// Set for every frame a layout combination is held, not only the frame the
// layout changes in. Every button in those combinations means something to a
// title as well - L3, R3, the shoulders, Select - so without this a layout
// change also fires whatever the game has on them. Suppressing only the edge
// frame was not enough: a press is held across many frames and the title saw
// all of them but the first. The combinations are deliberately unusual, so a
// pad holding one meant the layout change and nothing else; dropping the
// frame's input wholesale is enough and needs no per-button bookkeeping.
static bool s_layout_combo_held_this_frame = false;

// The frontend's video views (RETRO_ENVIRONMENT_GET_VIDEO_VIEWS_STATUS), as of
// this retro_run: whether it lays out the screens of a frame itself, and
// whether it shows both eyes. 0 where it has none.
static unsigned s_views_status = 0;
// Cleared once the frontend did not know the call: it is not asked again.
static bool s_views_status_supported = true;
// The frontend holds a map from the core, which an empty one takes back.
static bool s_views_map_sent = false;
// The frontend refused the last map, which was logged.
static bool s_views_map_rejected = false;

static retro_hw_render_callback s_hw_render{};

#ifdef ENABLE_OPENGL
static void* cemu_gl_get_proc(const char* name)
{
	return s_hw_render.get_proc_address ? (void*)s_hw_render.get_proc_address(name) : nullptr;
}
#endif

#ifdef ENABLE_VULKAN
// Vulkan HW render interface
static const struct retro_hw_render_interface_vulkan* s_vk_interface = nullptr;
static struct retro_vulkan_image s_vk_present_image{};
#endif

// ============================================================================
// DRC display helpers (lowercase iequals lives below in the options section;
// duplicate the few lines we need here to avoid a forward-decl)
// ============================================================================

static bool libretro_drc_iequals(const char* a, const char* b)
{
	if (!a || !b)
		return false;
	while (*a && *b)
	{
		const char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
		const char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
		if (ca != cb)
			return false;
		++a;
		++b;
	}
	return *a == 0 && *b == 0;
}

// The option values are the labels the user picks from, so they are matched as
// such. An unknown one - an .opt file from a newer build, or an edited one -
// falls back to the slot's default rather than refusing to start.
static LibretroScreenLayout libretro_parse_screen_layout(const char* v, LibretroScreenLayout fallback)
{
	if (!v)
		return fallback;
	if (libretro_drc_iequals(v, "Default Screen")) return LibretroScreenLayout::Tv;
	if (libretro_drc_iequals(v, "GamePad Screen")) return LibretroScreenLayout::GamePad;
	if (libretro_drc_iequals(v, "Side by Side")) return LibretroScreenLayout::SideBySide;
	if (libretro_drc_iequals(v, "Top Bottom")) return LibretroScreenLayout::TopBottom;
	if (libretro_drc_iequals(v, "Picture in Picture")) return LibretroScreenLayout::PictureInPicture;
	if (libretro_drc_iequals(v, "Both Screens")) return LibretroScreenLayout::BothScreens;
	return fallback;
}

static const char* libretro_screen_layout_name(LibretroScreenLayout layout)
{
	switch (layout)
	{
	case LibretroScreenLayout::Tv: return "Default Screen";
	case LibretroScreenLayout::GamePad: return "GamePad Screen";
	case LibretroScreenLayout::SideBySide: return "Side by Side";
	case LibretroScreenLayout::TopBottom: return "Top Bottom";
	case LibretroScreenLayout::PictureInPicture: return "Picture in Picture";
	case LibretroScreenLayout::BothScreens: return "Both Screens";
	}
	return "Default Screen";
}

// The size each picture was last drawn at, which Both Screens packs: the TV's
// [0] and the GamePad's [1]. Noted by the renderers as they draw them, on the
// GPU thread, and read by the frontend's thread for a touch, so atomic. Until
// a picture has been drawn, the size the core's output starts at (the
// Internal Resolution option) for the TV, and 854x480 for the GamePad, which
// that option leaves alone: it resizes only 16:9 targets, and 854x480 is not
// quite (LatteTexture's isScreenShaped). Cleared when content unloads.
// Packed (libretro_pack_size).
static std::atomic<uint32_t> s_screen_size[2]{};

static void libretro_screen_size(bool padView, uint32_t& width, uint32_t& height)
{
	uint32_t size = s_screen_size[padView].load(std::memory_order_relaxed);
	if (!size)
		size = padView ? libretro_pack_size(854, 480) : s_tv_start_size.load(std::memory_order_relaxed);
	width = libretro_size_width(size);
	height = libretro_size_height(size);
}

void LibretroDRC_NoteScreenSize(bool padView, uint32 width, uint32 height)
{
	s_screen_size[padView].store(width && height ? libretro_pack_size(width, height) : 0, std::memory_order_relaxed);
}

void LibretroDRC_PackedSize(uint32& width, uint32& height)
{
	uint32_t tvW, tvH, padW, padH;
	libretro_screen_size(false, tvW, tvH);
	libretro_screen_size(true, padW, padH);
	// The same whichever comes first
	LibretroViews_PackedSize(tvW, tvH, padW, padH, width, height);
}

static bool libretro_drc_needs_pad_view()
{
	return LibretroDRC_Layout() != LibretroScreenLayout::Tv;
}

// Shared DRC helpers (declared in LibretroDRC.h, also called from VulkanRenderer).
bool LibretroDRC_ShouldRenderScreen(bool padView)
{
	switch (LibretroDRC_Layout())
	{
	case LibretroScreenLayout::Tv:
		return !padView;
	case LibretroScreenLayout::GamePad:
		return padView;
	case LibretroScreenLayout::SideBySide:
	case LibretroScreenLayout::TopBottom:
	case LibretroScreenLayout::PictureInPicture:
	case LibretroScreenLayout::BothScreens:
		return true;
	}
	return !padView;
}

bool LibretroDRC_OutputFollowsScreen(bool padView)
{
	const LibretroScreenLayout layout = LibretroDRC_Layout();
	// Both pictures, packed (LibretroDRC_PackedSize)
	if (layout == LibretroScreenLayout::BothScreens)
		return true;
	return padView == (layout == LibretroScreenLayout::GamePad);
}

void LibretroDRC_DefaultOutputSize(uint32& width, uint32& height)
{
	const uint32_t size = s_tv_start_size.load(std::memory_order_relaxed);
	width = libretro_size_width(size);
	height = libretro_size_height(size);
}

static void libretro_compute_viewport(uint32 state, bool padView,
	int dstWidth, int dstHeight,
	int& outX, int& outY, int& outWidth, int& outHeight);

void LibretroDRC_ComputeViewport(bool padView,
	int dstWidth, int dstHeight,
	int& outX, int& outY, int& outWidth, int& outHeight)
{
	libretro_compute_viewport(LibretroDRC_State(), padView, dstWidth, dstHeight, outX, outY, outWidth, outHeight);
}

// Both screens from one reading of the layout
std::array<int, 10> LibretroDRC_Arrangement(int dstWidth, int dstHeight)
{
	const uint32 state = LibretroDRC_State();
	std::array<int, 10> arrangement{dstWidth, dstHeight};
	libretro_compute_viewport(state, false, dstWidth, dstHeight,
		arrangement[2], arrangement[3], arrangement[4], arrangement[5]);
	libretro_compute_viewport(state, true, dstWidth, dstHeight,
		arrangement[6], arrangement[7], arrangement[8], arrangement[9]);
	return arrangement;
}

static void libretro_compute_viewport(uint32 state, bool padView,
	int dstWidth, int dstHeight,
	int& outX, int& outY, int& outWidth, int& outHeight)
{
	// Top-left origin convention. GL callers flip Y at their site.
	const bool swapped = LibretroDRC_Swapped(state);
	const bool isPrimary = swapped ? padView : !padView;

	switch (LibretroDRC_Layout(state))
	{
	case LibretroScreenLayout::Tv:
	case LibretroScreenLayout::GamePad:
		outX = 0;
		outY = 0;
		outWidth = dstWidth;
		outHeight = dstHeight;
		return;

	case LibretroScreenLayout::SideBySide:
	{
		const int primaryWidth = (dstWidth * 80) / 100;
		const int secondaryWidth = dstWidth - primaryWidth;
		int primaryHeight = (primaryWidth * 9) / 16;
		if (primaryHeight > dstHeight) primaryHeight = dstHeight;
		int secondaryHeight = (secondaryWidth * 9) / 16;
		if (secondaryHeight > dstHeight) secondaryHeight = dstHeight;
		if (isPrimary)
		{
			outX = 0;
			outY = 0;
			outWidth = primaryWidth;
			outHeight = primaryHeight;
		}
		else
		{
			outX = primaryWidth;
			outY = dstHeight - secondaryHeight;
			outWidth = secondaryWidth;
			outHeight = secondaryHeight;
		}
		return;
	}

	case LibretroScreenLayout::TopBottom:
		if (isPrimary)
		{
			outX = 0;
			outY = 0;
			outWidth = dstWidth;
			outHeight = (dstHeight * 70) / 100;
		}
		else
		{
			outX = 0;
			outY = (dstHeight * 70) / 100;
			outWidth = dstWidth;
			outHeight = (dstHeight * 30) / 100;
		}
		return;

	case LibretroScreenLayout::PictureInPicture:
		if (isPrimary)
		{
			outX = 0;
			outY = 0;
			outWidth = dstWidth;
			outHeight = dstHeight;
		}
		else
		{
			outWidth = (dstWidth * 20) / 100;
			outHeight = (dstHeight * 20) / 100;
			outX = dstWidth - outWidth - 10;
			outY = dstHeight - outHeight - 10;
		}
		return;

	case LibretroScreenLayout::BothScreens:
	{
		uint32_t tvW, tvH, padW, padH;
		libretro_screen_size(false, tvW, tvH);
		libretro_screen_size(true, padW, padH);
		const LibretroFrameScreens frame = LibretroViews_FrameScreens(LibretroScreenLayout::BothScreens,
			swapped, (uint32_t)dstWidth, (uint32_t)dstHeight, tvW, tvH, padW, padH);
		const LibretroScreenRect& r = frame.screens[isPrimary ? 0 : 1];
		outX = r.x;
		outY = r.y;
		outWidth = r.width;
		outHeight = r.height;
		return;
	}
	}
}

// ============================================================================
// OpenGL Canvas Callbacks for libretro
// ============================================================================

#ifdef ENABLE_OPENGL
class LibretroGLCanvasCallbacks : public OpenGLCanvasCallbacks
{
public:
	LibretroGLCanvasCallbacks()
	{
		SetOpenGLCanvasCallbacks(this);
	}

	~LibretroGLCanvasCallbacks()
	{
		ClearOpenGLCanvasCallbacks();
	}

	bool HasPadViewOpen() const override
	{
		return libretro_drc_needs_pad_view();
	}

	bool ShouldRenderScreen(bool padView) const override
	{
		return LibretroDRC_ShouldRenderScreen(padView);
	}

	void AdjustScreenViewport(bool padView, sint32 windowWidth, sint32 windowHeight,
		sint32& outX, sint32& outY, sint32& outWidth, sint32& outHeight) const override
	{
		// Shared helper returns top-left origin; OpenGL expects bottom-up Y.
		int x, y, w, h;
		LibretroDRC_ComputeViewport(padView, windowWidth, windowHeight, x, y, w, h);
		outX = x;
		outY = windowHeight - y - h;
		outWidth = w;
		outHeight = h;
	}

	bool MakeCurrent(bool padView) override
	{
		// One context, the frontend's, and it is current whenever the GPU runs:
		// the GPU is a cothread of the frontend's thread (Latte.h), run from
		// inside the callbacks during which libretro guarantees it.
		if (padView)
			return false;
		return s_hw_render_initialized && !s_shutting_down;
	}

	void* GetProcAddress(const char* name) const override
	{
		return cemu_gl_get_proc(name);
	}

	void SwapBuffers(bool swapTV, bool swapDRC) override
	{
		if (s_shutting_down)
			return;
		if (!swapTV && !swapDRC)
			return;
		// The picture stays where it was drawn; retro_run blits it into the
		// frontend's framebuffer on the same context. Only which framebuffer and
		// how much of it are handed over. At the size the backbuffer was drawn at
		// (libretro_gl_picture_size).
		extern GLuint libretro_getBackbufferFBO(int, int);
		int width, height;
		WindowSystem::GetWindowPhysSize(width, height);
		if (width <= 0 || height <= 0)
		{
			width = SCREEN_WIDTH;
			height = SCREEN_HEIGHT;
		}
		s_gl_frame_fbo = libretro_getBackbufferFBO(width, height);
		s_gl_frame_width = width;
		s_gl_frame_height = height;
		libretro_signal_frame_ready((uint32_t)width, (uint32_t)height);
		// The frame is the frontend's now: give its thread back until the next
		// retro_run. Only for the TV swap - a DRC swap is part of the same frame,
		// and stopping at both would halve the frame rate of a title that does
		// them separately.
		if (swapTV)
			Latte_GpuYield(LatteGpuYield::Frame);
	}
};

static std::unique_ptr<LibretroGLCanvasCallbacks> s_gl_callbacks;
#endif // ENABLE_OPENGL

// ============================================================================
// Libretro input state
// ============================================================================

struct LibretroInputState
{
	// Indexed by VPADController::ButtonId, so it has to be as long as that
	// enum: kButtonId_StickR is 16, and a [16] array made storing an R3 press
	// a write into left_x below it.
	int16_t buttons[VPADController::kButtonId_Max]{};
	int16_t left_x = 0, left_y = 0;
	int16_t right_x = 0, right_y = 0;
	bool touch_pressed = false;
	int16_t touch_x = 0; // -0x7fff..0x7fff
	int16_t touch_y = 0;
};

static LibretroInputState s_input_state;

// Mouse cursor over the GamePad screen. RetroArch draws none, so the core
// draws an arrow at the pointer, on the GamePad picture only. It shows once
// the pointer moves with nothing pressed, which only a mouse does; a press
// that jumps to a new spot (a touchscreen) or three seconds without movement
// hide it again. Written by retro_run, read by the renderer thread.
static std::atomic<int32_t> s_cursor_x{0}, s_cursor_y{0};
static std::atomic_bool s_cursor_shown{false};
static bool s_cursor_prev_pressed = false;
static std::chrono::steady_clock::time_point s_cursor_last_move;

static void libretro_update_cursor(bool pressed, int16_t px, int16_t py)
{
	const auto now = std::chrono::steady_clock::now();
	const int32_t dx = (int32_t)px - s_cursor_x.load(std::memory_order_relaxed);
	const int32_t dy = (int32_t)py - s_cursor_y.load(std::memory_order_relaxed);
	const bool moved = dx != 0 || dy != 0;
	if (pressed && !s_cursor_prev_pressed)
	{
		// A mouse clicks where it already is; a finger lands somewhere new.
		if (std::abs(dx) > 0x400 || std::abs(dy) > 0x400)
			s_cursor_shown.store(false, std::memory_order_relaxed);
	}
	else if (moved && !pressed && !s_cursor_prev_pressed && (px != 0 || py != 0))
	{
		// (0,0) is what a touchscreen reports once the finger is gone.
		s_cursor_shown.store(true, std::memory_order_relaxed);
		s_cursor_last_move = now;
	}
	else if (moved && pressed)
		s_cursor_last_move = now;
	if (!pressed && s_cursor_shown.load(std::memory_order_relaxed) && now - s_cursor_last_move > std::chrono::seconds(3))
		s_cursor_shown.store(false, std::memory_order_relaxed);
	if (moved && !(px == 0 && py == 0 && !pressed))
	{
		s_cursor_x.store(px, std::memory_order_relaxed);
		s_cursor_y.store(py, std::memory_order_relaxed);
	}
	s_cursor_prev_pressed = pressed;
}

// 12x19 arrow: 'B' outline, 'W' fill, '.' transparent.
const char* const g_libretro_cursor_shape[] = {
	"B...........",
	"BB..........",
	"BWB.........",
	"BWWB........",
	"BWWWB.......",
	"BWWWWB......",
	"BWWWWWB.....",
	"BWWWWWWB....",
	"BWWWWWWWB...",
	"BWWWWWWWWB..",
	"BWWWWWWWWWB.",
	"BWWWWWWBBBBB",
	"BWWWBWWB....",
	"BWWBBWWB....",
	"BWB..BWWB...",
	"BB...BWWB...",
	"B.....BWWB..",
	"......BWWB..",
	".......BB...",
};
const int g_libretro_cursor_rows = (int)(sizeof(g_libretro_cursor_shape) / sizeof(g_libretro_cursor_shape[0]));

// Raw per-port RetroPad state. The GamePad above is built from port 0 only;
// this is what LibretroController hands to Cemu's InputManager, which is what
// drives the Wii Remotes.
// HOME, past the sixteen RetroPad ids: joypad id 16, RetroXR's numbering
// (JoypadIdCount.h). Asked for ONLY when the frontend said it answers that many
// ids: RetroArch reads joypad id 16 as its own left-stick-right bind, which
// would press HOME with the stick. Without the call a GamePad or Pro Controller
// has no HOME; a remote's HOME is on L either way.
constexpr uint32_t RETROXR_JOYPAD_ID_HOME = RETRO_DEVICE_ID_JOYPAD_RETROXR_HOME;
constexpr uint32_t kLibretroJoypadButtons = 17;
// How many joypad ids this frontend answers: 16 unless it says more
// (RETRO_ENVIRONMENT_GET_JOYPAD_ID_COUNT, asked at load).
static uint32_t s_joypad_ids = 16;

struct LibretroPortState
{
	int16_t buttons[kLibretroJoypadButtons]{};
	int16_t left_x = 0, left_y = 0;
	int16_t right_x = 0, right_y = 0;
};

static LibretroPortState s_port_state[kLibretroMaxPorts];

// GamePad Motion: RetroArch's sensors on port 1 (a phone's own, or a
// controller's through the input driver), turned into the GamePad's motion
// as upstream turns SDL's controller sensors into it. Sampled in retro_run;
// the guest reads the latest sample.
static retro_sensor_interface s_sensor_interface{};
static bool s_motion_active = false;
// The handler and the clock are retro_run's thread's alone; the sample is
// handed to the guest's threads through a SeqlockValue, so a VPADRead on the
// emulated CPU and the frame that samples the sensors never wait on each other
static WiiUMotionHandler s_motion_handler;
struct GamePadMotion
{
	MotionSample motion;
	double correction;
	bool valid;
};
static SeqlockValue<GamePadMotion> s_motion_sample;
// Monotonic across sensor disable/enable, including while no one polls VPADRead.
static double s_motion_correction = 0;
extern double vpad_gamepad_acc_correction(float magnitude, float seconds);
// GamePad Motion Filter, kept apart from the handler: a reset of the handler
// (s_motion_handler = {}) must not drop it.
static bool s_motion_exact = false;
static std::chrono::steady_clock::time_point s_motion_last{};

static void libretro_set_motion(bool want)
{
	if (s_motion_active && !want && s_sensor_interface.set_sensor_state)
	{
		s_sensor_interface.set_sensor_state(0, RETRO_SENSOR_ACCELEROMETER_DISABLE, 0);
		s_sensor_interface.set_sensor_state(0, RETRO_SENSOR_GYROSCOPE_DISABLE, 0);
	}
	if (want && !s_motion_active)
	{
		s_sensor_interface = {};
		const bool got = environ_cb(RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE, &s_sensor_interface) &&
			s_sensor_interface.set_sensor_state && s_sensor_interface.get_sensor_input;
		const bool acc = got && s_sensor_interface.set_sensor_state(0, RETRO_SENSOR_ACCELEROMETER_ENABLE, 200);
		const bool gyro = got && s_sensor_interface.set_sensor_state(0, RETRO_SENSOR_GYROSCOPE_ENABLE, 200);
		s_motion_active = acc && gyro;
		libretro_log(s_motion_active ? RETRO_LOG_INFO : RETRO_LOG_WARN,
			"GamePad Motion: %s (sensor interface %s, accelerometer %s, gyroscope %s)\n",
			s_motion_active ? "on" : "unavailable", got ? "yes" : "no", acc ? "yes" : "no", gyro ? "yes" : "no");
		if (!s_motion_active && got)
		{
			s_sensor_interface.set_sensor_state(0, RETRO_SENSOR_ACCELEROMETER_DISABLE, 0);
			s_sensor_interface.set_sensor_state(0, RETRO_SENSOR_GYROSCOPE_DISABLE, 0);
		}
		s_motion_handler = {};
		s_motion_handler.setExactSensors(s_motion_exact);
		s_motion_sample.Store({{}, s_motion_correction, false});
		s_motion_last = {};
		return;
	}
	if (!want && s_motion_active)
	{
		s_motion_active = false;
		s_motion_sample.Store({{}, s_motion_correction, false});
	}
}

static void libretro_poll_motion()
{
	if (!s_motion_active)
		return;
	// libretro's axes are Android's - x right, y up, z towards the user, the
	// accelerometer in g, the gyroscope in rad/s counter-clockwise - which are
	// SDL's for a controller too, so the conversion is upstream's for SDL
	auto get = [](unsigned id) { return s_sensor_interface.get_sensor_input(0, id); };
	const float ax = get(RETRO_SENSOR_ACCELEROMETER_X), ay = get(RETRO_SENSOR_ACCELEROMETER_Y),
		az = get(RETRO_SENSOR_ACCELEROMETER_Z);
	const float gx = get(RETRO_SENSOR_GYROSCOPE_X), gy = get(RETRO_SENSOR_GYROSCOPE_Y),
		gz = get(RETRO_SENSOR_GYROSCOPE_Z);
	const auto now = std::chrono::steady_clock::now();
	const float dt = s_motion_last == std::chrono::steady_clock::time_point{}
		? 1.0f / 60.0f
		: std::chrono::duration<float>(now - s_motion_last).count();
	s_motion_last = now;
	const float step = std::clamp(dt, 0.0001f, 0.25f);
	s_motion_handler.processMotionSample(step,
		gx, -gy, -gz, -ax, ay, az);
	auto motion = s_motion_handler.getMotionSample();
	s_motion_correction += vpad_gamepad_acc_correction(motion.getVPADAccMagnitude(), step);
	s_motion_sample.Store({motion, s_motion_correction, true});
}

// GamePad Motion Filter: Exact Sensors skips the IMU's bias learning and its
// slow-turn gate (Mahony.h), which are for real gyroscopes.
static void libretro_set_motion_exact(bool exact)
{
	// retro_run's thread, as the handler is (the core options are applied there)
	static int s_last = -1;
	s_motion_exact = exact;
	s_motion_handler.setExactSensors(exact);
	if (s_last != (int)exact)
	{
		s_last = (int)exact;
		cemuLog_log(LogType::Force, "libretro: GamePad Motion Filter: {}", exact
			? "Exact Sensors (no bias learning, no slow-turn gate)" : "Real Sensors (standalone's filtering)");
	}
}

// For vpad.cpp: the GamePad's motion, false when GamePad Motion is off or
// the frontend has no sensors
bool libretro_get_gamepad_motion(MotionSample& out, double& correction)
{
	const auto sample = s_motion_sample.Load();
	correction = sample.correction;
	out = sample.motion;
	return sample.valid;
}

// ---- Rumble ----------------------------------------------------------------
//
// Through the frontend's rumble interface, from retro_run, only when a port's
// value changes. Two sources feed it. The Wii Remotes and the Pro and Classic
// Controllers are InputManager controllers, and Cemu turns their motor on and
// off through LibretroController::start_rumble/stop_rumble. The GamePad is not:
// vpad.cpp reads it from port 0 directly, so VPADControlMotor hands its pattern
// to the core, which plays it the way VPADController::update does - one bit per
// 1/60 s, at most five patterns queued.
static retro_set_rumble_state_t s_rumble_cb = nullptr;

// Stick dead zone, per the Stick Dead Zone options: [0] player 1 (the GamePad,
// or the controller on port 1), [1] ports 2 to 4. A fraction of full travel.
static std::atomic<float> s_stick_deadzone[2] = {0.25f, 0.25f};
static std::atomic<uint16_t> s_rumble_strength{0xFFFF};
static std::atomic<bool> s_port_rumble[kLibretroMaxPorts]{};
static uint16_t s_rumble_sent[kLibretroMaxPorts]{};

// The guest's threads push patterns and clear, retro_run's thread plays them:
// a queue of fixed slots, made once at retro_init, with no lock on either side
// and nothing allocated while a game plays (input/rumble_queue.c).
static rumble_queue_t* s_vpad_rumble = nullptr;

bool libretro_vpad_rumble_push(const uint8* pattern, uint8 length)
{
	return s_vpad_rumble && rumble_queue_push(s_vpad_rumble, pattern, length);
}

void libretro_vpad_rumble_clear()
{
	if (s_vpad_rumble)
		rumble_queue_clear(s_vpad_rumble);
}

void libretro_set_port_rumble(uint32_t port, bool on)
{
	if (port < kLibretroMaxPorts)
		s_port_rumble[port].store(on, std::memory_order_relaxed);
}

// The GamePad motor's state for this frame.
static bool libretro_vpad_rumble_step()
{
	return s_vpad_rumble && rumble_queue_step(s_vpad_rumble,
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

static void libretro_send_rumble(uint32_t port, uint16_t value)
{
	if (!s_rumble_cb || s_rumble_sent[port] == value)
		return;
	s_rumble_cb(port, RETRO_RUMBLE_STRONG, value);
	s_rumble_cb(port, RETRO_RUMBLE_WEAK, value);
	s_rumble_sent[port] = value;
}

bool libretro_gamepad_on_port1();

static void libretro_update_rumble()
{
	const bool vpadOn = libretro_vpad_rumble_step();
	const uint16_t strength = s_rumble_strength.load(std::memory_order_relaxed);
	for (uint32_t port = 0; port < kLibretroMaxPorts; ++port)
	{
		const bool on = s_port_rumble[port].load(std::memory_order_relaxed) || (port == 0 && vpadOn);
		libretro_send_rumble(port, on ? strength : 0);
	}
}

// A motor left on would keep going after the game is gone, or through the
// restart of a reset.
static void libretro_stop_rumble()
{
	libretro_vpad_rumble_clear();
	for (uint32_t port = 0; port < kLibretroMaxPorts; ++port)
	{
		s_port_rumble[port].store(false, std::memory_order_relaxed);
		libretro_send_rumble(port, 0);
	}
}

// How many of them are worth asking the frontend about. Every port costs
// twenty calls into the frontend per frame, and the ones above this are not
// bound to anything: with Wii Remote input off, ports 2 to 4 drive nothing at
// all, so polling them is sixty calls a frame spent on answers nobody reads.
// Set when the controllers are set up; until then assume they all matter.
static uint32_t s_polled_ports = kLibretroMaxPorts;

// ---- Emulated controller profiles ------------------------------------------
//
// What a port drives is a libretro device type, which is what the frontend has
// a menu for (RetroArch: Controls > Port N > Device Type), so there is no core
// option for it.
//
// Ports 2-4 can each be a Wii Remote, a Wii U Pro Controller or a Classic
// Controller. All three derive from WPADController, so padscore already knows
// what to do with any of them - get_device_type() is what tells the title which
// one it found, and nothing else in the emulation has to change.
//
// Port 1 is the GamePad, which does not go through InputManager at all:
// vpad.cpp reads the libretro callbacks directly (see libretro_poll_input).
// It can drive a Wii Remote as well, which is not a profile change - it is one
// pad answering for both. Or it can be a Wii U Pro Controller instead, as
// player 1 can be in standalone: then there is no GamePad, VPADRead hands
// channel 0 an empty sample rather than reporting it missing, as upstream does
// when none is configured, and port 1 is the first WPAD channel.
//
// A remote held sideways is its own device type rather than a setting, because
// nothing about it reaches the emulation: a title is never told which way the
// remote is being held, and the hardware reports the same bits either way. What
// changes is which physical direction a player means, so the mapping is where
// it belongs - the d-pad turns a quarter turn and 1 and 2 become the buttons
// under the thumb.
#define RETRO_DEVICE_WIIMOTE                   RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 0)
#define RETRO_DEVICE_PRO                       RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 1)
#define RETRO_DEVICE_CLASSIC                   RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 2)
#define RETRO_DEVICE_GAMEPAD_WIIMOTE           RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 3)
#define RETRO_DEVICE_WIIMOTE_SIDEWAYS          RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 4)
#define RETRO_DEVICE_GAMEPAD_WIIMOTE_SIDEWAYS  RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 5)
// What is plugged into the remote's extension port is a device type too, and
// unlike the grip it DOES reach the emulation: padscore reports it to the title
// (WPADController::get_device_type), and a Nunchuk adds a stick, C and Z and
// an accelerometer of its own, a MotionPlus a gyroscope. There is no sideways
// remote with a Nunchuk, because there is no such way to hold one.
#define RETRO_DEVICE_WIIMOTE_NUNCHUK           RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 6)
#define RETRO_DEVICE_WIIMOTE_MOTIONPLUS        RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 7)
#define RETRO_DEVICE_WIIMOTE_MOTIONPLUS_SIDEWAYS RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 8)
#define RETRO_DEVICE_WIIMOTE_MOTIONPLUS_NUNCHUK RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 9)

// Port 1 is the GamePad; the rest start empty, which is what the core did
// before any of this was selectable.
static unsigned s_port_device[kLibretroMaxPorts] = {
	RETRO_DEVICE_JOYPAD, RETRO_DEVICE_NONE, RETRO_DEVICE_NONE, RETRO_DEVICE_NONE,
};

// Whether port 1 drives the GamePad. Set to the Pro Controller it does not:
// VPADRead then hands the title an empty GamePad sample, as standalone does
// when no GamePad is configured, and port 1 is WPAD channel 1 instead.
bool libretro_gamepad_on_port1()
{
	return s_port_device[0] != RETRO_DEVICE_PRO;
}

// ---- Wii Remotes: motion and pointer ----------------------------------------
//
// A Wii Remote on ports 2-4 reads three things from the frontend besides its
// buttons, each only when the matching option asks for it:
//
//   Its accelerometer, and with a MotionPlus fitted its gyroscope, from the
//   sensor interface on that port (Wii Remote Motion). A Nunchuk's own
//   accelerometer is the same port's sensor sub-device 1 (SensorIndex.h), the
//   way RetroXR's Dolphin fork reads it: one player, two accelerometers, and
//   ports mean players. A frontend that does not know sub-devices refuses
//   sub-device 1 and the Nunchuk simply lies still.
//
//   The frontend sends both in the remote's own frame - the one its report
//   carries and Dolphin reads - in g and rad/s. Into Cemu's frame they go as
//   upstream's real-Wiimote reader put them (-x, -z, y). That is a reflection,
//   so the gyroscope, an axial vector, takes the opposite sign of the same
//   swap: (x, z, -y). libretro_poll_motion does the same for the GamePad.
//
//   Where it points (Wii Remote Pointer), as one of:
//     pointer - the frontend's pointer over the TV picture: a mouse or a
//               touchscreen in RetroArch, as standalone aims a remote with the
//               mouse.
//     ir      - the IR camera's own view: up to four dots on pointer indices
//               0-3 of the remote's port, X and Y over the camera's 0..1 field
//               (the positive half of the pointer range), PRESSED when a dot
//               is seen. What RetroXR sends its Dolphin fork, unchanged, so a
//               frontend that projects the sensor bar into a remote's camera
//               serves both cores. The dots become the cursor the way
//               upstream's reader for a real remote did it (track a pair, take
//               its middle, undo the remote's roll), because Cemu's padscore
//               takes one position, not the dots.
//
// Port 1 has none of this: its sensors and its pointer are the GamePad's.
struct LibretroIrCamera
{
	std::array<Vector2f, 4> dots{}, prev_dots{};
	std::array<bool, 4> visible{};
	Vector2f position{}, prev_position{}, middle{};
	float distance = 0.0f;
	std::pair<int, int> indices{0, 1};
	PositionVisibility visibility = PositionVisibility::NONE;
};

struct LibretroRemote
{
	// What libretro_setup_controllers put on the port.
	bool active = false;
	bool nunchuk = false;
	bool motion_plus = false;
	// What the frontend agreed to give.
	bool accel = false;
	bool gyro = false;
	bool nunchuk_accel = false;

	WiiUMotionHandler remote_handler, nunchuk_handler;
	MotionSample remote_sample, nunchuk_sample;
	std::chrono::steady_clock::time_point last{};
	// About the remote's pointing axis, from its accelerometer; turns the IR
	// dots back upright, as the real remote's reader did.
	float roll = 0.0f;

	LibretroIrCamera ir;
};

enum class LibretroRemotePointer { Disabled, Pointer, Ir };

// The frontend's thread alone writes and reads these (retro_run, the options,
// the ports' setup, unload). The emulation's input threads read what each port
// last published (s_remotes_out), never this.
static LibretroRemote s_remotes[kLibretroMaxPorts];

// What padscore's threads read of a remote: one plain value per port, handed over
// through a SeqlockValue as the GamePad's motion is, so neither side waits.
struct LibretroRemoteOut
{
	bool active = false;
	bool accel = false;
	bool nunchuk_accel = false;
	bool pointer = false;
	MotionSample remote_sample{}, nunchuk_sample{};
	Vector2f position{}, prev_position{};
	PositionVisibility visibility = PositionVisibility::NONE;
};
static SeqlockValue<LibretroRemoteOut> s_remotes_out[kLibretroMaxPorts];
static bool s_remote_motion_wanted = false;
static LibretroRemotePointer s_remote_pointer = LibretroRemotePointer::Pointer;

static void libretro_publish_remote(uint32_t port)
{
	const LibretroRemote& r = s_remotes[port];
	LibretroRemoteOut out;
	out.active = r.active;
	out.accel = r.accel;
	out.nunchuk_accel = r.nunchuk_accel;
	out.pointer = s_remote_pointer != LibretroRemotePointer::Disabled;
	out.remote_sample = r.remote_sample;
	out.nunchuk_sample = r.nunchuk_sample;
	out.position = r.ir.position;
	out.prev_position = r.ir.prev_position;
	out.visibility = r.ir.visibility;
	s_remotes_out[port].Store(out);
}

static void libretro_publish_remotes()
{
	for (uint32_t port = 0; port < kLibretroMaxPorts; ++port)
		libretro_publish_remote(port);
}

// The sensor interface, asked for once and shared with GamePad Motion.
static bool libretro_have_sensor_interface()
{
	if (s_sensor_interface.set_sensor_state && s_sensor_interface.get_sensor_input)
		return true;
	retro_sensor_interface iface{};
	if (!environ_cb || !environ_cb(RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE, &iface) ||
		!iface.set_sensor_state || !iface.get_sensor_input)
		return false;
	s_sensor_interface = iface;
	return true;
}

static bool libretro_remote_sensor(uint32_t port, unsigned sub, bool gyro, bool on)
{
	const unsigned action = gyro
		? (on ? RETRO_SENSOR_GYROSCOPE_ENABLE : RETRO_SENSOR_GYROSCOPE_DISABLE)
		: (on ? RETRO_SENSOR_ACCELEROMETER_ENABLE : RETRO_SENSOR_ACCELEROMETER_DISABLE);
	return s_sensor_interface.set_sensor_state(port,
		static_cast<retro_sensor_action>(RETRO_SENSOR_ID(sub, action)), on ? 200 : 0);
}

// Turn each remote port's sensors on or off to match what is plugged in and
// the option. Runs when either changes; asks the frontend only for a change.
static void libretro_update_remote_sensors()
{
	for (uint32_t port = 1; port < kLibretroMaxPorts; ++port)
	{
		LibretroRemote& r = s_remotes[port];
		const bool want = s_remote_motion_wanted && r.active;
		const bool wantGyro = want && r.motion_plus;
		const bool wantNunchuk = want && r.nunchuk;
		if (want == r.accel && wantGyro == r.gyro && wantNunchuk == r.nunchuk_accel)
			continue;

		bool accel = false, gyro = false, nunchuk = false;
		const bool iface = libretro_have_sensor_interface();
		if (iface)
		{
			if (r.accel && !want) libretro_remote_sensor(port, 0, false, false);
			if (r.gyro && !wantGyro) libretro_remote_sensor(port, 0, true, false);
			if (r.nunchuk_accel && !wantNunchuk) libretro_remote_sensor(port, 1, false, false);
			accel = want && (r.accel || libretro_remote_sensor(port, 0, false, true));
			gyro = wantGyro && (r.gyro || libretro_remote_sensor(port, 0, true, true));
			nunchuk = wantNunchuk && (r.nunchuk_accel || libretro_remote_sensor(port, 1, false, true));
		}

		r.accel = accel;
		r.gyro = gyro;
		r.nunchuk_accel = nunchuk;
		r.remote_handler = {};
		r.nunchuk_handler = {};
		r.remote_sample = {};
		r.nunchuk_sample = {};
		r.last = {};
		r.roll = 0.0f;

		if (!want)
			continue;
		const bool missing = !accel || (wantGyro && !gyro) || (wantNunchuk && !nunchuk);
		libretro_log(missing ? RETRO_LOG_WARN : RETRO_LOG_INFO,
			"Wii Remote Motion on port %u: sensor interface %s, accelerometer %s, MotionPlus gyroscope %s, Nunchuk accelerometer %s\n",
			(unsigned)port + 1, iface ? "yes" : "no", accel ? "yes" : "no",
			wantGyro ? (gyro ? "yes" : "no") : "not fitted",
			wantNunchuk ? (nunchuk ? "yes" : "no") : "not fitted");
	}
	// What is plugged in, and what the frontend gave, as the emulation sees it.
	libretro_publish_remotes();
}

static void libretro_set_remote_motion(bool want)
{
	if (s_remote_motion_wanted == want)
		return;
	s_remote_motion_wanted = want;
	libretro_update_remote_sensors();
}

static void libretro_set_remote_pointer(LibretroRemotePointer mode)
{
	if (s_remote_pointer == mode)
		return;
	s_remote_pointer = mode;
	for (LibretroRemote& r : s_remotes)
		r.ir = {};
	libretro_publish_remotes();
	libretro_log(RETRO_LOG_INFO, "Wii Remote Pointer: %s\n",
		mode == LibretroRemotePointer::Ir ? "IR camera" : mode == LibretroRemotePointer::Pointer ? "pointer" : "off");
}

// Upstream's WiimoteControllerProvider::calculate_ir_position, for the dots
// the frontend sent: follow the pair it had, or the pair nearest it in angle
// and spacing; the cursor is their middle, or where one of them alone says the
// middle moved to.
static void libretro_ir_position(LibretroIrCamera& ir)
{
	ir.prev_position = ir.position;

	std::pair<int, int> indices = ir.indices;
	if (ir.middle.x != 0)
	{
		const float lastAngle = std::atan(ir.middle.y / ir.middle.x);
		float bestDistance = std::numeric_limits<float>::max();
		for (int i = 0; i < 4; ++i)
		{
			if (!ir.visible[i])
				continue;
			for (int j = i + 1; j < 4; ++j)
			{
				if (!ir.visible[j])
					continue;
				const Vector2f mid = (ir.dots[i] + ir.dots[j]) / 2.0f;
				if (mid.x == 0)
					continue;
				const float angle = std::atan(mid.y / mid.x);
				if (std::abs(lastAngle - angle) > (10.0f * 3.14159265358979f / 180.0f))
					continue;
				const float distance = std::abs(ir.distance - (ir.dots[i] - ir.dots[j]).Length());
				if (distance > 0.1f && distance > bestDistance)
					continue;
				bestDistance = distance;
				indices = {i, j};
			}
		}
	}

	if (ir.visible[indices.first] && ir.visible[indices.second])
	{
		ir.prev_dots[indices.first] = ir.dots[indices.first];
		ir.prev_dots[indices.second] = ir.dots[indices.second];
		ir.position = (ir.dots[indices.first] + ir.dots[indices.second]) / 2.0f;
		ir.middle = ir.position;
		ir.distance = (ir.dots[indices.first] - ir.dots[indices.second]).Length();
		ir.indices = indices;
		ir.visibility = PositionVisibility::FULL;
	}
	else if (ir.visible[indices.first])
	{
		ir.position = ir.middle + (ir.dots[indices.first] - ir.prev_dots[indices.first]);
		ir.visibility = PositionVisibility::PARTIAL;
	}
	else if (ir.visible[indices.second])
	{
		ir.position = ir.middle + (ir.dots[indices.second] - ir.prev_dots[indices.second]);
		ir.visibility = PositionVisibility::PARTIAL;
	}
	else
		ir.visibility = PositionVisibility::NONE;
}

// From retro_run, after input_poll_cb: every remote's sensors and pointer.
static void libretro_poll_remotes(uint32_t polledPorts)
{
	const auto now = std::chrono::steady_clock::now();
	for (uint32_t port = 1; port < polledPorts && port < kLibretroMaxPorts; ++port)
	{
		LibretroRemote& r = s_remotes[port];
		if (!r.active)
			continue;

		float ax = 0, ay = 0, az = 0, gx = 0, gy = 0, gz = 0, nx = 0, ny = 0, nz = 0;
		if (r.accel)
		{
			auto get = [port](unsigned sub, unsigned id) {
				return s_sensor_interface.get_sensor_input(port, RETRO_SENSOR_ID(sub, id));
			};
			ax = get(0, RETRO_SENSOR_ACCELEROMETER_X);
			ay = get(0, RETRO_SENSOR_ACCELEROMETER_Y);
			az = get(0, RETRO_SENSOR_ACCELEROMETER_Z);
			if (r.gyro)
			{
				gx = get(0, RETRO_SENSOR_GYROSCOPE_X);
				gy = get(0, RETRO_SENSOR_GYROSCOPE_Y);
				gz = get(0, RETRO_SENSOR_GYROSCOPE_Z);
			}
			if (r.nunchuk_accel)
			{
				nx = get(1, RETRO_SENSOR_ACCELEROMETER_X);
				ny = get(1, RETRO_SENSOR_ACCELEROMETER_Y);
				nz = get(1, RETRO_SENSOR_ACCELEROMETER_Z);
			}
		}

		std::array<Vector2f, 4> dots{};
		std::array<bool, 4> seen{};
		Vector2f cursor{};
		bool cursorShown = false;
		if (s_remote_pointer == LibretroRemotePointer::Ir)
		{
			for (unsigned i = 0; i < 4; ++i)
			{
				seen[i] = input_state_cb(port, RETRO_DEVICE_POINTER, i, RETRO_DEVICE_ID_POINTER_PRESSED) != 0;
				const float x = std::clamp(input_state_cb(port, RETRO_DEVICE_POINTER, i, RETRO_DEVICE_ID_POINTER_X) / 32767.0f, 0.0f, 1.0f);
				const float y = std::clamp(input_state_cb(port, RETRO_DEVICE_POINTER, i, RETRO_DEVICE_ID_POINTER_Y) / 32767.0f, 0.0f, 1.0f);
				// A light to the right of where the remote points lands high in
				// the camera's x, so the cursor goes the other way.
				dots[i] = {1.0f - x, y};
			}
		}
		else if (s_remote_pointer == LibretroRemotePointer::Pointer && LibretroDRC_ShouldRenderScreen(false))
		{
			const int32_t px = input_state_cb(port, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
			const int32_t py = input_state_cb(port, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
			const bool offscreen = input_state_cb(port, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_IS_OFFSCREEN) != 0;
			const int w = (int)libretro_out_width(), h = (int)libretro_out_height();
			const int canvasX = (int)((px + 0x7fff) * (int64_t)w / (2 * 0x7fff));
			const int canvasY = (int)((py + 0x7fff) * (int64_t)h / (2 * 0x7fff));
			int tvX, tvY, tvW, tvH;
			LibretroDRC_ComputeViewport(false, w, h, tvX, tvY, tvW, tvH);
			if (!offscreen && tvW > 0 && tvH > 0 && canvasX >= tvX && canvasX < tvX + tvW &&
				canvasY >= tvY && canvasY < tvY + tvH)
			{
				cursor = {(float)(canvasX - tvX) / (float)tvW, (float)(canvasY - tvY) / (float)tvH};
				cursorShown = true;
			}
		}

		if (r.accel)
		{
			const float dt = r.last == std::chrono::steady_clock::time_point{}
				? 1.0f / 60.0f
				: std::chrono::duration<float>(now - r.last).count();
			r.last = now;
			const float step = std::clamp(dt, 0.0001f, 0.25f);
			r.remote_handler.processMotionSample(step, gx, gz, -gy, -ax, -az, ay);
			r.remote_sample = r.remote_handler.getMotionSample();
			if (r.nunchuk_accel)
			{
				r.nunchuk_handler.processMotionSample(step, 0.0f, 0.0f, 0.0f, -nx, -nz, ny);
				r.nunchuk_sample = r.nunchuk_handler.getMotionSample();
			}
			// Upstream's roll: zero lying flat, buttons up. Left alone while
			// the remote is pointed nearly straight up or down, where x and z
			// say nothing about it.
			if (std::sqrt(ax * ax + az * az) > 0.5f)
				r.roll = std::atan2(az, ax) - (3.14159265358979f / 2.0f);
		}

		LibretroIrCamera& ir = r.ir;
		if (s_remote_pointer == LibretroRemotePointer::Ir)
		{
			const float c = std::cos(r.roll), s = std::sin(r.roll);
			for (unsigned i = 0; i < 4; ++i)
			{
				ir.visible[i] = seen[i];
				Vector2f d = dots[i] - 0.5f;
				ir.dots[i] = Vector2f(d.x * c - d.y * s, d.x * s + d.y * c) + 0.5f;
			}
			libretro_ir_position(ir);
		}
		else if (s_remote_pointer == LibretroRemotePointer::Pointer)
		{
			ir.prev_position = ir.position;
			if (cursorShown)
				ir.position = cursor;
			ir.visibility = cursorShown ? PositionVisibility::FULL : PositionVisibility::NONE;
		}
		libretro_publish_remote(port);
	}
}

// For LibretroController: the remote's motion (sub 0) or its Nunchuk's (sub
// 1). False when the frontend gives that one none.
bool libretro_get_remote_motion(uint32_t port, uint32_t sub, MotionSample* out)
{
	if (port >= kLibretroMaxPorts)
		return false;
	const LibretroRemoteOut r = s_remotes_out[port].Load();
	const bool have = r.active && (sub == 0 ? r.accel : r.nunchuk_accel);
	if (have && out)
		*out = sub == 0 ? r.remote_sample : r.nunchuk_sample;
	return have;
}

// For LibretroController: where the remote points. False when Wii Remote
// Pointer is off, or nothing on the port can point.
bool libretro_get_remote_pointer(uint32_t port, Vector2f* position, Vector2f* prev,
	PositionVisibility* visibility)
{
	if (port >= kLibretroMaxPorts)
		return false;
	const LibretroRemoteOut r = s_remotes_out[port].Load();
	if (!r.active || !r.pointer)
		return false;
	if (position) *position = r.position;
	if (prev) *prev = r.prev_position;
	if (visibility) *visibility = r.visibility;
	return true;
}

// ---- Amiibo: the GamePad's NFC reader --------------------------------------
//
// Through the frontend's NFC reader (NfcInterface.h: GET_NFC_INTERFACE, the
// interface proposed upstream in libretro/RetroArch#19754). The frontend IS
// the reader - a real one, or a virtual one serving amiibo dumps - and the core
// reads the figure's bytes from it and writes a save back to it.
//
// While a title runs the reader scans. When a figure arrives (TAG_PRESENT after
// anything else, which a swap of figures also reports once) its bytes go to
// nfc::TouchTagFromData, the touch standalone's Touch NFC File makes: nn_nfp
// takes it when the title uses the amiibo library, nfc's own tag otherwise.
// Cemu still keeps a touch only for a moment (1.5 s and 2 s) and lets go by
// itself, as upstream does; a figure taken off the reader sooner is let go of
// then. A save to the figure is queued from the emulated thread and written to
// the reader in the next retro_run, and before the core unloads.
static retro_nfc_interface s_nfc{};
static bool s_nfc_have = false;
static bool s_nfc_scanning = false;
static retro_nfc_status s_nfc_last = RETRO_NFC_STATUS_UNSUPPORTED;
// A figure's bytes as read, and a save on its way back: the emulated thread
// puts the save, retro_run takes it (no lock, nothing allocated in play). An
// amiibo is 540 bytes; some dumps carry 572, the rest is padding.
static constexpr unsigned kNfcMaxBytes = 1024;
static uint8 s_nfc_read_buf[kNfcMaxBytes];
static mailbox_t s_nfc_save_box;
static uint8 s_nfc_save[kNfcMaxBytes];
static unsigned s_nfc_save_size = 0;

static void libretro_nfc_attach()
{
	s_nfc = {};
	s_nfc_have = false;
	s_nfc_scanning = false;
	s_nfc_last = RETRO_NFC_STATUS_UNSUPPORTED;
	mailbox_init(&s_nfc_save_box);
	if (!environ_cb)
		return;
	// 113, not the PR's 99 (upstream's GET_VIDEO_DECODE_INTERFACE).
	s_nfc.version = RETRO_NFC_INTERFACE_VERSION;
	const bool got = environ_cb(RETRO_ENVIRONMENT_GET_NFC_INTERFACE, &s_nfc);
	// Version 1 is all this needs: scan, status, tag info, read and write.
	s_nfc_have = got && s_nfc.version >= 1 && s_nfc.start_scan && s_nfc.stop_scan &&
		s_nfc.get_status && s_nfc.get_tag_info && s_nfc.read && s_nfc.write;
	libretro_log(RETRO_LOG_INFO, "amiibo: %s\n", s_nfc_have
		? fmt::format("the frontend's NFC reader, interface version {}", s_nfc.version).c_str()
		: got ? "the frontend's NFC interface lacks a call this needs, so there is no reader"
			  : "the frontend has no NFC interface, so there is no reader");
}

// The latest save to the figure, written to the reader. From retro_run and at unload.
static void libretro_nfc_flush()
{
	if (!mailbox_begin_take(&s_nfc_save_box))
		return;
	if (s_nfc_have)
	{
		const int written = s_nfc.write(0, s_nfc_save, s_nfc_save_size);
		if (written == (int)s_nfc_save_size)
			libretro_log(RETRO_LOG_INFO, "amiibo: save written to the figure (%d bytes)\n", written);
		else
			libretro_log(RETRO_LOG_WARN, "amiibo: the reader did not take the save (%d of %u bytes): the figure is gone or refused it\n",
				written, s_nfc_save_size);
	}
	mailbox_end_take(&s_nfc_save_box);
}

static void libretro_nfc_poll()
{
	if (!s_nfc_have || !s_game_loaded)
		return;
	if (!s_nfc_scanning)
	{
		s_nfc_scanning = s_nfc.start_scan();
		libretro_log(s_nfc_scanning ? RETRO_LOG_INFO : RETRO_LOG_WARN, "amiibo: the reader %s\n",
			s_nfc_scanning ? "scans for a figure" : "would not start scanning");
		if (!s_nfc_scanning)
		{
			s_nfc_have = false;
			return;
		}
	}
	libretro_nfc_flush();

	const retro_nfc_status status = s_nfc.get_status();
	if (status == RETRO_NFC_STATUS_TAG_PRESENT && s_nfc_last != RETRO_NFC_STATUS_TAG_PRESENT)
	{
		retro_nfc_tag_info info{};
		size_t size = 0;
		if (s_nfc.get_tag_info(&info))
		{
			const unsigned want = info.mem_size ? std::min(info.mem_size, kNfcMaxBytes) : 540u;
			const int got = s_nfc.read(0, s_nfc_read_buf, want);
			size = got > 0 ? (size_t)got : 0;
		}
		const std::span<const uint8> bytes(s_nfc_read_buf, size);
		uint32 error = 0;
		// The writer runs on the emulated thread: a save waits in the box for
		// the next retro_run. Refused (the title reports a failed write) only
		// while the box is being emptied, or for a save larger than a tag.
		const bool ok = !bytes.empty() && nfc::TouchTagFromData(bytes, [](std::span<const uint8> save) {
			if (save.size() > kNfcMaxBytes || !mailbox_begin_put(&s_nfc_save_box))
				return false;
			memcpy(s_nfc_save, save.data(), save.size());
			s_nfc_save_size = (unsigned)save.size();
			mailbox_end_put(&s_nfc_save_box);
			return true;
		}, &error);
		libretro_log(ok ? RETRO_LOG_INFO : RETRO_LOG_WARN, ok
			? "amiibo: figure on the GamePad (%u bytes, tag type %d)\n"
			: "amiibo: figure refused (%u bytes, tag type %d, error %u)\n",
			(unsigned)bytes.size(), (int)info.type, (unsigned)error);
	}
	else if (status != RETRO_NFC_STATUS_TAG_PRESENT && s_nfc_last == RETRO_NFC_STATUS_TAG_PRESENT)
	{
		if (nfc::HasTag())
			nfc::ReleaseTag();
		libretro_log(RETRO_LOG_INFO, "amiibo: figure off the GamePad\n");
	}
	s_nfc_last = status;
}

static void libretro_nfc_detach()
{
	libretro_nfc_flush();
	if (s_nfc_have && s_nfc_scanning)
		s_nfc.stop_scan();
	s_nfc = {};
	s_nfc_have = false;
	s_nfc_scanning = false;
}

// ---- Toy bases: the Portal of Power, the Infinity Base, the Toy Pad --------
//
// The emulated USB bases (cemu_emulate_*) have figures put on them by the
// frontend through the accessory interface (AccessoryInterface.h): each spot
// on a base is a reader, and a figure is a dump file handed to one. Standalone
// did this from its Emulated USB Devices window.
//
//   Portal of Power   16 readers, one per figure on it; the portal picks the
//                     slot itself, keeping a returning figure's.
//   Infinity Base     9 readers, its positions in order: 0-2 the hexagon,
//                     3-5 player one, 6-8 player two.
//   Toy Pad           7 readers, its spots in order: 1 the centre pad,
//                     0, 3, 4 the left, 2, 5, 6 the right.
//
// Only the bases switched on are published, as the title sees them when it
// starts. A figure's bytes go to the base through its FigureMail
// (nsyshid/FigureMail.h): the base's command runner puts it on, so its state
// is still only ever touched by one thread. A title's write to a figure comes
// back the same way and is saved to the dump in the next retro_run. insert,
// remove and the saves run on retro_run's thread; a spot keeps its dump's path
// in place, and nothing is allocated in play but the file opened for a save.
enum class LibretroToyBase : uint8 { Portal, Infinity, ToyPad };

struct LibretroToySpot
{
	LibretroToyBase base;
	uint8 spot;
	bool present = false;
	char path[1024] = {};
};

static std::vector<LibretroToySpot> s_toy_spots;
static std::vector<retro_accessory_reader> s_toy_readers;
static retro_accessory_interface s_toy_iface{};
static bool s_toy_published = false;
// a figure read from its dump, and one coming back: the largest is a Skylander
static uint8 s_toy_buffer[nsyshid::SKY_FIGURE_SIZE];

static const char* const kInfinityPositionNames[nsyshid::MAX_FIGURES] = {
	"Infinity Base hexagon", "Infinity Base hexagon, second disc", "Infinity Base hexagon, third disc",
	"Infinity Base player one", "Infinity Base player one, first ability", "Infinity Base player one, second ability",
	"Infinity Base player two", "Infinity Base player two, first ability", "Infinity Base player two, second ability",
};
static const char* const kToyPadSpotNames[nsyshid::DIM_SPOTS] = {
	"Toy Pad left", "Toy Pad centre", "Toy Pad right",
	"Toy Pad left", "Toy Pad left", "Toy Pad right", "Toy Pad right",
};

static unsigned libretro_toy_kind(LibretroToyBase base)
{
	switch (base)
	{
	case LibretroToyBase::Portal: return RETRO_ACCESSORY_SKYLANDER;
	case LibretroToyBase::Infinity: return RETRO_ACCESSORY_INFINITY_FIGURE;
	default: return RETRO_ACCESSORY_DIMENSIONS_TAG;
	}
}

static size_t libretro_toy_size(LibretroToyBase base)
{
	switch (base)
	{
	case LibretroToyBase::Portal: return nsyshid::SKY_FIGURE_SIZE;
	case LibretroToyBase::Infinity: return nsyshid::INF_FIGURE_SIZE;
	default: return nsyshid::DIM_FIGURE_SIZE;
	}
}

static bool libretro_toy_place(const LibretroToySpot& spot, const uint8* figure)
{
	switch (spot.base)
	{
	case LibretroToyBase::Portal: return nsyshid::g_skyportal.PlaceFigure(spot.spot, figure);
	case LibretroToyBase::Infinity: return nsyshid::g_infinitybase.PlaceFigure(spot.spot, figure);
	default: return nsyshid::g_dimensionstoypad.PlaceFigure(spot.spot, figure);
	}
}

static bool libretro_toy_take_save(const LibretroToySpot& spot, uint8* figure)
{
	switch (spot.base)
	{
	case LibretroToyBase::Portal: return nsyshid::g_skyportal.TakeSave(spot.spot, figure);
	case LibretroToyBase::Infinity: return nsyshid::g_infinitybase.TakeSave(spot.spot, figure);
	default: return nsyshid::g_dimensionstoypad.TakeSave(spot.spot, figure);
	}
}

// A title's latest write to the spot's figure, into its dump.
static void libretro_toy_save(const LibretroToySpot& spot, const char* name)
{
	if (!spot.path[0] || !libretro_toy_take_save(spot, s_toy_buffer))
		return;
	const size_t size = libretro_toy_size(spot.base);
	FileStream* file = FileStream::openFile2(_utf8ToPath(spot.path), true);
	if (!file)
	{
		libretro_log(RETRO_LOG_WARN, "toy bases: %s: the title wrote to the figure, but %s cannot be written: the save is lost\n", name, spot.path);
		return;
	}
	file->SetPosition(0);
	file->writeData(s_toy_buffer, (uint32)size);
	delete file;
}

static bool libretro_toy_remove(unsigned reader)
{
	if (reader >= s_toy_spots.size())
		return false;
	LibretroToySpot& spot = s_toy_spots[reader];
	if (!spot.present)
		return true;
	libretro_toy_save(spot, s_toy_readers[reader].name);
	bool ok;
	switch (spot.base)
	{
	case LibretroToyBase::Portal: ok = nsyshid::g_skyportal.RemoveFigure(spot.spot); break;
	case LibretroToyBase::Infinity: ok = nsyshid::g_infinitybase.RemoveFigure(spot.spot); break;
	default: ok = nsyshid::g_dimensionstoypad.RemoveFigure(spot.spot); break;
	}
	if (!ok)
	{
		libretro_log(RETRO_LOG_WARN, "toy bases: %s is busy, the figure stays on (reader %u)\n", s_toy_readers[reader].name, reader);
		return false;
	}
	spot.present = false;
	libretro_log(RETRO_LOG_INFO, "toy bases: %s emptied (reader %u)\n", s_toy_readers[reader].name, reader);
	return true;
}

static bool libretro_toy_insert(unsigned reader, const char* path)
{
	if (reader >= s_toy_spots.size() || !path || !*path)
		return false;
	LibretroToySpot& spot = s_toy_spots[reader];
	const char* name = s_toy_readers[reader].name;
	const size_t size = libretro_toy_size(spot.base);
	if (strlen(path) >= sizeof(spot.path))
	{
		libretro_log(RETRO_LOG_WARN, "toy bases: %s refused %s: the path is too long\n", name, path);
		return false;
	}
	FileStream* file = FileStream::openFile2(_utf8ToPath(path), false);
	if (!file || file->GetSize() < size)
	{
		libretro_log(RETRO_LOG_WARN, "toy bases: %s refused %s: %s\n", name, path,
			file ? "the file is smaller than a figure of this kind" : "the file cannot be opened");
		delete file;
		return false;
	}
	file->SetPosition(0);
	const bool read = file->readData(s_toy_buffer, (uint32)size) == size;
	delete file;
	if (!read)
	{
		libretro_log(RETRO_LOG_WARN, "toy bases: %s could not read %s\n", name, path);
		return false;
	}
	// what the last figure here left unsaved, to its own dump first
	if (spot.present)
		libretro_toy_save(spot, name);
	if (!libretro_toy_place(spot, s_toy_buffer))
	{
		libretro_log(RETRO_LOG_WARN, "toy bases: %s is busy, %s not placed\n", name, path);
		return false;
	}
	strcpy(spot.path, path);
	spot.present = true;
	libretro_log(RETRO_LOG_INFO, "toy bases: %s on %s (reader %u)\n", path, name, reader);
	return true;
}

static bool libretro_toy_is_present(unsigned reader)
{
	return reader < s_toy_spots.size() && s_toy_spots[reader].present;
}

// From retro_run: each figure a title wrote to, into its dump.
static void libretro_toys_poll()
{
	for (size_t i = 0; i < s_toy_spots.size(); ++i)
		if (s_toy_spots[i].present)
			libretro_toy_save(s_toy_spots[i], s_toy_readers[i].name);
}

// Every figure off, its last write saved; and what had not reached a base yet dropped.
static void libretro_toys_clear()
{
	for (unsigned i = 0; i < s_toy_spots.size(); ++i)
	{
		LibretroToySpot& spot = s_toy_spots[i];
		if (spot.present)
			libretro_toy_save(spot, s_toy_readers[i].name);
		spot.present = false;
		spot.path[0] = 0;
	}
	nsyshid::g_skyportal.DropPending();
	nsyshid::g_infinitybase.DropPending();
	nsyshid::g_dimensionstoypad.DropPending();
}

// The spots of the bases switched on, to the frontend. At a title's start, and
// again after a reset, which may have switched a base on or off.
static void libretro_toys_publish()
{
	libretro_toys_clear();
	s_toy_spots.clear();
	s_toy_readers.clear();
	const auto& usb = GetConfig().emulated_usb_devices;
	auto add = [](LibretroToyBase base, uint8 spot, const char* name) {
		s_toy_spots.push_back({base, spot});
		s_toy_readers.push_back({libretro_toy_kind(base), RETRO_ACCESSORY_PORT_CONSOLE, 0u, name});
	};
	if (usb.emulate_skylander_portal)
		for (uint8 i = 0; i < nsyshid::MAX_SKYLANDERS; ++i)
			add(LibretroToyBase::Portal, i, "Portal of Power");
	if (usb.emulate_infinity_base)
		for (uint8 i = 0; i < nsyshid::MAX_FIGURES; ++i)
			add(LibretroToyBase::Infinity, i, kInfinityPositionNames[i]);
	if (usb.emulate_dimensions_toypad)
		for (uint8 i = 0; i < nsyshid::DIM_SPOTS; ++i)
			add(LibretroToyBase::ToyPad, i, kToyPadSpotNames[i]);
	if (!environ_cb || (s_toy_readers.empty() && !s_toy_published))
		return;
	s_toy_iface = {};
	s_toy_iface.interface_version = RETRO_ACCESSORY_INTERFACE_VERSION;
	s_toy_iface.num_readers = (unsigned)s_toy_readers.size();
	s_toy_iface.readers = s_toy_readers.empty() ? nullptr : s_toy_readers.data();
	s_toy_iface.insert = libretro_toy_insert;
	s_toy_iface.remove = libretro_toy_remove;
	s_toy_iface.is_present = libretro_toy_is_present;
	s_toy_published = environ_cb(RETRO_ENVIRONMENT_SET_ACCESSORY_INTERFACE, &s_toy_iface);
	if (s_toy_published)
		libretro_log(RETRO_LOG_INFO, "toy bases: %u spot(s) handed to the frontend\n", (unsigned)s_toy_readers.size());
	else
		libretro_log(RETRO_LOG_INFO, "toy bases: the frontend has no accessory interface, so no figure can be put on a base\n");
}

// At unload: the figures off, their writes saved, and the readers withdrawn.
static void libretro_toys_detach()
{
	libretro_toys_clear();
	s_toy_spots.clear();
	s_toy_readers.clear();
	if (s_toy_published && environ_cb)
	{
		s_toy_iface.num_readers = 0;
		s_toy_iface.readers = nullptr;
		environ_cb(RETRO_ENVIRONMENT_SET_ACCESSORY_INTERFACE, &s_toy_iface);
	}
	s_toy_published = false;
}

// Defined below, next to the mappings it applies; called from
// retro_set_controller_port_device, which comes before it.
static void libretro_setup_controllers();

// ============================================================================
// Forward declarations from main.cpp
// ============================================================================

// The IOSU services this core has to stop before the library goes away. Their
// own headers pull in IOSU/ headers that only resolve with src/Cafe on the
// include path, which this one does not have.
void iosuIoctl_requestShutdown();
bool iosuIoctl_hasWaiters();
bool iosuIoctl_waitForWorkersToStop(int timeoutMs);
uint32_t iosuIoctl_runningWorkerCount();
void iosuIoctl_resetAfterWorkersStopped();

namespace iosu
{
	namespace odm { void Shutdown(); }
	namespace act { void Stop(); }
	namespace mcp { void Shutdown(); }
	namespace fsa { void Shutdown(); }
}

extern void CemuCommonInit();
// Ends the TSC rate measurement CemuCommonInit started (PPCTimer.cpp)
extern void PPCTimer_shutdown();
extern std::atomic_bool g_isGPUInitFinished;

// Called by CemuCommonInit() at every init stage. Cemu's own log.txt is only
// created part-way through that function, and a segfault takes the frontend's
// process down with it, so the frontend log is where the breadcrumbs have to go.
void LibretroInitProgress(const char* stage)
{
	libretro_log(RETRO_LOG_INFO, "init stage: %s\n", stage);
}

// ============================================================================
// Helper: Initialize paths for libretro
// ============================================================================

// Put a sentence on the screen, not only in the log. Message interface v1 gives
// a priority and a duration and is what a modern frontend wants; the old
// SET_MESSAGE is a frame count, so it is converted at the 60 fps the interface
// assumes, and is all an older one understands.
static void libretro_show_message(unsigned level, unsigned durationMs, const char* text)
{
	libretro_log(level >= RETRO_LOG_ERROR ? RETRO_LOG_ERROR : RETRO_LOG_INFO, "%s\n", text);

	if (!environ_cb)
		return;

	unsigned version = 0;
	if (environ_cb(RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION, &version) && version >= 1)
	{
		struct retro_message_ext msg = {};
		msg.msg = text;
		msg.duration = durationMs;
		msg.priority = 3;
		msg.level = (enum retro_log_level)level;
		msg.target = RETRO_MESSAGE_TARGET_ALL;
		msg.type = RETRO_MESSAGE_TYPE_NOTIFICATION;
		msg.progress = -1;
		environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &msg);
		return;
	}

	struct retro_message msg = {};
	msg.msg = text;
	msg.frames = (unsigned)(durationMs * s_output_fps / 1000);
	environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &msg);
}

static void libretro_show_message(unsigned level, unsigned durationMs, const std::string& text)
{
	libretro_show_message(level, durationMs, text.c_str());
}

// Where mlc01 lives, decided in libretro_init_paths and applied after the
// settings file is read (which would otherwise overwrite it).
static fs::path s_mlc_path;

// What a Wii U has in its storage from the factory, and standalone Cemu
// creates in mlc01 on its first run (CemuApp::CreateDefaultMLCFiles, in the wx
// GUI this core does not have): the title folders, Mii Maker's save folders
// and the system language and country lists. Without Mii Maker's db folders a
// game cannot create the Mii database - "File create failed for
// .../1004a100/user/common/db/FFL_HDB.dat" - and Mario Kart 8 crashed right
// after its title screen (issue #26). Only what is missing is created.
static void libretro_create_default_mlc_files(const fs::path& mlc)
{
	const fs::path directories[] = {
		mlc / "sys",
		mlc / "usr",
		mlc / "usr/title/00050000", // base
		mlc / "usr/title/0005000c", // dlc
		mlc / "usr/title/0005000e", // update
		mlc / "usr/save/00050010/1004a000/user/common/db", // Mii Maker, for each region
		mlc / "usr/save/00050010/1004a100/user/common/db",
		mlc / "usr/save/00050010/1004a200/user/common/db",
		mlc / "sys/title/0005001b/1005c000/content", // language and country lists
	};
	for (const auto& dir : directories)
		FileStream::CreateDirectories(dir);

	const fs::path langDir = mlc / "sys/title/0005001b/1005c000/content";
	// each formatted into one buffer and written whole
	if (!FileStream::Exists(langDir / "language.txt"))
	{
		fmt::memory_buffer out;
		for (const char* lang : { "ja", "en", "fr", "de", "it", "es", "zh", "ko", "nl", "pt", "ru", "zh" })
			fmt::format_to(std::back_inserter(out), "\"{}\",\n", lang);
		FileStream::WriteFile(langDir / "language.txt", out.data(), out.size());
	}
	if (!FileStream::Exists(langDir / "country.txt"))
	{
		fmt::memory_buffer out;
		for (size_t i = 0; i < NCrypto::GetCountryCount(); i++)
		{
			const char* code = NCrypto::GetCountryAsString(i);
			if (boost::iequals(code, "NN"))
				fmt::format_to(std::back_inserter(out), "NULL,\n");
			else
				fmt::format_to(std::back_inserter(out), "\"{}\",\n", code);
		}
		FileStream::WriteFile(langDir / "country.txt", out.data(), out.size());
	}
}

// The Wii U Menu's men.rpx in mlc01 (libretro_wiiu_menu_path), or empty;
// found as the paths are, at init.
static fs::path libretro_wiiu_menu_path();
static std::string s_wiiu_menu_path;

static void libretro_init_paths()
{
	const char* system_dir = nullptr;
	const char* save_dir = nullptr;

	if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir) && system_dir)
	{
		// Use system/Cemu as the main directory
	}
	else
	{
		system_dir = ".";
	}

	if (environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &save_dir) && save_dir)
	{
		// Use save dir for MLC
	}
	else
	{
		save_dir = system_dir;
	}

	// RetroArch can already sort saves per core, in which case the directory it
	// hands over is named after this one - and appending our own would make
	// saves/Cemu/Cemu. Add the subdirectory only where it is not there yet.
	const auto in_named_dir = [](const fs::path& dir) {
		fs::path named = dir;
		if (named.filename() != "Cemu")
			named /= "Cemu";
		return named;
	};

	fs::path sysPath = in_named_dir(_utf8ToPath(system_dir));
	fs::path savePath = in_named_dir(_utf8ToPath(save_dir));

	FileStream::CreateDirectories(sysPath);
	FileStream::CreateDirectories(savePath);
	// mlc01 is where every save goes, and by libretro convention writable
	// per-user data belongs in the save directory rather than the system one.
	// It used to land in system/Cemu/mlc01, because that is what Cemu derives
	// from the user data path when no mlc path is configured.
	s_mlc_path = savePath / "mlc01";
	// What a load with no content boots, found now: retro_load_game allocates nothing
	s_wiiu_menu_path = _pathToUtf8(libretro_wiiu_menu_path());
	FileStream::CreateDirectories(s_mlc_path);

	// The cache path is the directory the shader cache lives *in*, not the
	// shader cache itself: everything that uses it asks for
	// "shaderCache/transferable/..." and so on. Handing it
	// system/Cemu/shaderCache is what produced
	// system/Cemu/shaderCache/shaderCache, with the outer one left empty.
	std::set<fs::path> failedWriteAccess;
	ActiveSettings::SetPaths(
		false,               // not portable
		sysPath / "Cemu",    // executable path (dummy)
		sysPath,             // user data path
		sysPath,             // config path
		sysPath,             // cache path
		sysPath,             // data path
		failedWriteAccess
	);

	// One-time move for anyone who built a cache under the doubled path, and
	// only while nothing is at the right place yet, so it can never merge two
	// caches or overwrite one.
	const fs::path strayCache = sysPath / "shaderCache" / "shaderCache";
	if (FileStream::IsDirectory(strayCache))
	{
		const fs::path properCache = sysPath / "shaderCache";
		bool occupied = false;
		for (const char* sub : {"transferable", "precompiled", "driver"})
			occupied = occupied || FileStream::Exists(properCache / sub);
		if (!occupied)
		{
			bool moved = true;
			for (FileStream::Dir d(strayCache); d.Next();)
				moved = FileStream::Rename(d.Path(), properCache / _utf8ToPath(d.Name())) && moved;
			if (moved)
			{
				FileStream::Remove(strayCache);
				libretro_log(RETRO_LOG_INFO, "moved the shader cache out of shaderCache/shaderCache\n");
			}
		}
	}
}

// ============================================================================
// Helper: Create libretro audio device
// ============================================================================

// No audio device is created here any more, and that was a bug rather than a
// tidy-up. This made one with 256 samples per block; AX hands FeedBlock a group
// of four 3 ms frames, which is 576. FeedBlock copies m_bytesPerBlock worth and
// no more, so every block AX produced was cut to under half and the rest
// dropped - the crackle that has been there since the ring landed.
//
// AXOut_init makes the device itself, with AX's own block size, and it only
// does so when there is not one already. So the device this made was the one
// that survived, on every run except the one after a reset: a reset destroys it
// in snd_core::reset and does not come back through here, which is why the
// audio after a reset was audibly better than the audio of a fresh start.

// ============================================================================
// Libretro API implementation
// ============================================================================

// ============================================================================
// Core options helpers (matching danprice/Cemu-Libretro)
// ============================================================================

static const char* libretro_get_option_value(const char* key)
{
	// Don't gate on whether the options were accepted: some RetroArch versions return
	// false from SET_VARIABLES even though they still happily serve values via
	// GET_VARIABLE (reads cached value from the .opt file).
	if (!environ_cb || !key)
		return nullptr;
	retro_variable var{key, nullptr};
	if (!environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var))
		return nullptr;
	return var.value;
}

static bool libretro_iequals(const char* a, const char* b)
{
	if (!a || !b)
		return false;
	for (; *a && *b; ++a, ++b)
	{
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
			return false;
	}
	return *a == *b;
}

static bool libretro_parse_enabled_disabled(const char* v, bool& out)
{
	if (!v) return false;
	if (libretro_iequals(v, "enabled") || libretro_iequals(v, "true") || libretro_iequals(v, "1") || libretro_iequals(v, "on"))
	{ out = true; return true; }
	if (libretro_iequals(v, "disabled") || libretro_iequals(v, "false") || libretro_iequals(v, "0") || libretro_iequals(v, "off"))
	{ out = false; return true; }
	return false;
}

static std::optional<CPUMode> libretro_parse_cpu_mode(const char* v)
{
	if (!v) return std::nullopt;
	// Auto is no override: the game profile's mode, else Cemu's own pick, as
	// standalone (it overrode the 27 profiles that set a mode; NNshi)
	if (libretro_iequals(v, "auto")) return std::nullopt;
	if (libretro_iequals(v, "singlecore_interpreter")) return CPUMode::SinglecoreInterpreter;
	if (libretro_iequals(v, "singlecore_recompiler")) return CPUMode::SinglecoreRecompiler;
	if (libretro_iequals(v, "multicore_recompiler")) return CPUMode::MulticoreRecompiler;
	// CPUMode has no multi-core interpreter member, and adding one would leak into
	// settings.xml and the GUI. The scheduler and the recompiler both already look
	// at LaunchSettings::ForceMultiCoreInterpreter(), so that flag carries it and
	// the mode itself stays MulticoreRecompiler (which is what the scheduler wants
	// to see for three cores).
	if (libretro_iequals(v, "multicore_interpreter")) return CPUMode::MulticoreRecompiler;
	return std::nullopt;
}

static bool libretro_is_multicore_interpreter(const char* v)
{
	return v && libretro_iequals(v, "multicore_interpreter");
}

static std::optional<PrecompiledShaderOption> libretro_parse_precompiled_shaders(const char* v)
{
	if (!v) return std::nullopt;
	// Auto is no override: the game profile's setting, else Auto
	if (libretro_iequals(v, "auto")) return std::nullopt;
	if (libretro_iequals(v, "enabled")) return PrecompiledShaderOption::Enable;
	if (libretro_iequals(v, "disabled")) return PrecompiledShaderOption::Disable;
	return std::nullopt;
}

// Writing a core option back. The frontend owns the value, but a core is
// allowed to set one, and this core has one value it must never leave behind:
// the conversion switch.
static void libretro_set_option_value(const char* key, const char* value)
{
	if (!environ_cb)
		return;
	struct retro_variable var{key, value};
	if (!environ_cb(RETRO_ENVIRONMENT_SET_VARIABLE, &var) && log_cb)
		libretro_log(RETRO_LOG_WARN, "the frontend would not set %s back to %s\n", key, value);
}

// A SAF URI is not a filesystem path: std::filesystem would put a backslash in
// it on Windows and normalise parts of it away everywhere. Joining by hand
// keeps whatever the frontend handed over intact.
static std::string libretro_path_join(const std::string& dir, const std::string& name)
{
	if (dir.empty())
		return name;
	std::string joined = dir;
	if (joined.back() != '/' && joined.back() != '\\')
		joined += '/';
	joined += name;
	return joined;
}

// Whether a directory can be written to, as reported by the frontend: VFS v5
// stats it and sets RETRO_VFS_STAT_IS_READONLY. (The authorized-locations list
// has a "flags" field that looks like it should answer this, but nothing fills
// it in - RetroArch returns 0 for every entry - and the header defines no bit
// for it, so it is the stat that is asked.) Going through the VFS means SAF
// paths are covered too. A frontend too old to answer is taken at its silence
// and the destination is offered.
//
// Nothing is written to find this out. A probe file used to be created and
// deleted in every candidate, on the reasoning that being allowed to write is
// not the same as having room - but that is a write and a delete per candidate
// at startup, possibly over the network, to pre-empt a failure the conversion
// itself reports perfectly well if it ever happens.
static bool libretro_directory_is_writable(const std::string& dir)
{
	const std::optional<bool> readOnly = FileStream::IsReadOnly(_utf8ToPath(dir));
	return !readOnly || !*readOnly;
}

// Everything a conversion could write to, in the order it is worth offering:
// beside the content, the system directory and its downloads folder, then
// whatever the frontend has been authorised to write to (SAF trees on
// Android). A candidate has to be a directory, has to be writable, and must
// not already hold the .wua this title would produce.
//
// Collected once and kept, rather than on every draw of the options. A
// destination that goes away in between is caught where it matters: the
// conversion re-collects before it starts, and fails there if nothing is left.
// The name the .wua is written under: the content's own, or for a title loaded
// as title.tmd the game's name from its meta.xml, then what it carries besides
// the base game (i30817, #23): " (vNN)" for the update, replacing a version
// already in the name, and " (DLC)".
static std::string libretro_wua_output_name(const fs::path& contentPath, GameInfo2& info)
{
	std::string name = _pathToUtf8(contentPath.stem());
	if (name.empty() || boost::iequals(name, "title"))
	{
		TitleInfo base(contentPath);
		if (base.IsValid() && base.ParseXmlInfo() && !base.GetMetaTitleName().empty())
			name = base.GetMetaTitleName();
	}
	// Names in meta.xml can hold line breaks and characters no file system takes
	for (char& c : name)
		if (c == '\n' || c == '\r' || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
			c = (c == '\n' || c == '\r') ? ' ' : '_';
	if (info.HasUpdate())
	{
		const std::string version = fmt::format("(v{})", info.GetUpdate().GetAppTitleVersion());
		static const std::regex versionInName(R"(\(v\d+\))", std::regex::icase);
		if (std::regex_search(name, versionInName))
			name = std::regex_replace(name, versionInName, version, std::regex_constants::format_first_only);
		else
			name += " " + version;
	}
	if (!info.GetAOC().empty() && !boost::icontains(name, "(DLC)"))
		name += " (DLC)";
	return name + ".wua";
}

static bool s_wua_destinations_collected = false;

static void libretro_collect_wua_destinations(bool force = false)
{
	if (s_wua_destinations_collected && !force)
		return;
	s_wua_destinations_collected = true;
	s_wua_destinations.clear();
	s_wua_unavailable_reason.clear();
	s_wua_convert_help.clear();

	if (s_game_path.empty())
	{
		s_wua_unavailable_reason = "no content is loaded";
		return;
	}

	const fs::path contentPath = _utf8ToPath(s_game_path);
	const std::string extension = _pathToUtf8(contentPath.extension());
	const bool isWua = libretro_iequals(extension.c_str(), ".wua");

	// What the title is made of where it runs: the highest version of the
	// update and of each DLC among every copy Cemu sees, as both running and
	// converting pick them (GameInfo2)
	TitleInfo contentTitle(contentPath);
	TitleId baseTitleId = 0;
	if (!contentTitle.IsValid() || !CafeTitleList::FindBaseTitleId(contentTitle.GetAppTitleId(), baseTitleId))
		baseTitleId = contentTitle.IsValid() ? contentTitle.GetAppTitleId() : 0;
	GameInfo2 gameInfo = baseTitleId ? CafeTitleList::GetGameInfo(baseTitleId) : GameInfo2();

	if (isWua)
	{
		// What this .wua itself holds, by title id and version: its title
		// folders, read from the archive, as the title list reads them
		std::map<TitleId, uint16> inWua;
		std::vector<ZArchiveEntry> root;
		if (ZArchivePtr zar = ZArchive_Open(contentPath); zar && ZArchive_ListDir(zar.get(), "", root))
		{
			for (const ZArchiveEntry& entry : root)
			{
				TitleId id;
				uint16 version;
				if (entry.node.dir &&
					TitleInfo::ParseWuaTitleFolderName(entry.name, id, version))
					inWua[id] = std::max(inWua[id], version);
			}
		}
		auto lacks = [&inWua](const TitleInfo& title) {
			if (!title.IsValid())
				return false;
			const auto it = inWua.find(title.GetAppTitleId());
			return it == inWua.end() || it->second < title.GetAppTitleVersion();
		};
		bool lacking = gameInfo.HasUpdate() && lacks(gameInfo.GetUpdate());
		for (const TitleInfo& aoc : gameInfo.GetAOC())
			lacking = lacking || lacks(aoc);
		if (!lacking)
		{
			s_wua_unavailable_reason = "this .wua already has the installed update and DLC";
			return;
		}
		s_wua_convert_help = "Click to update this game wua to add updates and dlcs.";
	}
	else if (gameInfo.HasUpdate() || gameInfo.HasAOC())
		s_wua_convert_help = "Click to convert this game, update and dlcs to wua.";
	else
		s_wua_convert_help = "Click to convert this game to wua.";

	std::vector<LibretroWuaDestination> candidates;
	auto add = [&candidates](std::string path, std::string label) {
		if (!path.empty())
			candidates.push_back({std::move(path), std::move(label)});
	};

	add(_pathToUtf8(contentPath.parent_path()), "Beside the content");

	// The system directory itself is for the frontend's own files, so only the
	// downloads folder beside it is offered.
	const char* system_dir = nullptr;
	if (environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir) && system_dir && *system_dir)
		add(libretro_path_join(system_dir, "downloads"), "Downloads folder");

	if (environ_cb)
	{
		struct retro_vfs_authorized_locations locations{};
		if (environ_cb(RETRO_ENVIRONMENT_GET_VFS_AUTHORIZED_LOCATIONS, &locations) && locations.locations)
		{
			for (size_t i = 0; i < locations.count; ++i)
			{
				const struct retro_vfs_authorized_location& loc = locations.locations[i];
				if (!loc.path || !*loc.path)
					continue;
				add(loc.path, (loc.label && *loc.label) ? loc.label : loc.path);
			}
		}
	}

	for (LibretroWuaDestination candidate : candidates)
	{
		const bool duplicate = std::any_of(s_wua_destinations.begin(), s_wua_destinations.end(),
			[&candidate](const LibretroWuaDestination& kept) { return kept.path == candidate.path; });
		if (duplicate)
			continue;
		if (!FileStream::IsDirectory(_utf8ToPath(candidate.path)))
			continue;
		if (!libretro_directory_is_writable(candidate.path))
		{
			libretro_log(RETRO_LOG_INFO, "not offering %s - the frontend says it is read-only\n",
				candidate.path.c_str());
			continue;
		}
		s_wua_destinations.push_back(std::move(candidate));
	}

	if (s_wua_destinations.empty())
		s_wua_unavailable_reason = "there is nowhere this core may write";

	libretro_log(RETRO_LOG_INFO, "%u place(s) to convert to%s%s\n",
		(unsigned)s_wua_destinations.size(),
		s_wua_unavailable_reason.empty() ? "" : ": ",
		s_wua_unavailable_reason.c_str());
}

static std::optional<CafeConsoleLanguage> libretro_parse_console_language(const char* v)
{
	if (!v) return std::nullopt;
	if (libretro_iequals(v, "Japanese")) return CafeConsoleLanguage::JA;
	if (libretro_iequals(v, "English")) return CafeConsoleLanguage::EN;
	if (libretro_iequals(v, "French")) return CafeConsoleLanguage::FR;
	if (libretro_iequals(v, "German")) return CafeConsoleLanguage::DE;
	if (libretro_iequals(v, "Italian")) return CafeConsoleLanguage::IT;
	if (libretro_iequals(v, "Spanish")) return CafeConsoleLanguage::ES;
	if (libretro_iequals(v, "Chinese")) return CafeConsoleLanguage::ZH;
	if (libretro_iequals(v, "Korean")) return CafeConsoleLanguage::KO;
	if (libretro_iequals(v, "Dutch")) return CafeConsoleLanguage::NL;
	if (libretro_iequals(v, "Portuguese")) return CafeConsoleLanguage::PT;
	if (libretro_iequals(v, "Russian")) return CafeConsoleLanguage::RU;
	if (libretro_iequals(v, "Taiwanese")) return CafeConsoleLanguage::TW;
	return std::nullopt;
}

static bool libretro_parse_internal_resolution(const char* v, unsigned& outWidth, unsigned& outHeight)
{
	if (!v) return false;
	// Multiples of the game's own resolution, so a value means the same in
	// every game and its .opt (sco): returned as the size they are for a 720p
	// game, which is what the scale and the output size are worked out from.
	// Below native is for hardware that cannot keep up; the presentation image
	// stays at the output size, so those render fewer pixels and are scaled up.
	if (libretro_iequals(v, "native")) { outWidth = 1280; outHeight = 720; return true; }
	if (libretro_iequals(v, "0.25x")) { outWidth = 320; outHeight = 180; return true; }
	if (libretro_iequals(v, "0.5x")) { outWidth = 640; outHeight = 360; return true; }
	if (libretro_iequals(v, "0.75x")) { outWidth = 960; outHeight = 540; return true; }
	if (libretro_iequals(v, "1.5x")) { outWidth = 1920; outHeight = 1080; return true; }
	if (libretro_iequals(v, "2x")) { outWidth = 2560; outHeight = 1440; return true; }
	if (libretro_iequals(v, "3x")) { outWidth = 3840; outHeight = 2160; return true; }
	// The sizes the option used to have, from .opt files written then
	if (libretro_iequals(v, "640x360")) { outWidth = 640; outHeight = 360; return true; }
	if (libretro_iequals(v, "960x540")) { outWidth = 960; outHeight = 540; return true; }
	if (libretro_iequals(v, "1280x720")) { outWidth = 1280; outHeight = 720; return true; }
	if (libretro_iequals(v, "1920x1080")) { outWidth = 1920; outHeight = 1080; return true; }
	if (libretro_iequals(v, "2560x1440")) { outWidth = 2560; outHeight = 1440; return true; }
	if (libretro_iequals(v, "3840x2160")) { outWidth = 3840; outHeight = 2160; return true; }
	return false;
}

static LibretroLayoutButton libretro_parse_layout_button(const char* v)
{
	if (!v)
		return LibretroLayoutButton::None;
	if (libretro_drc_iequals(v, "Select + L3")) return LibretroLayoutButton::SelectL3;
	if (libretro_drc_iequals(v, "Select + R3")) return LibretroLayoutButton::SelectR3;
	if (libretro_drc_iequals(v, "L + R + L2 + R2 + L3 + R3")) return LibretroLayoutButton::AllShoulders;
	if (libretro_drc_iequals(v, "Tab")) return LibretroLayoutButton::KeyTab;
	return LibretroLayoutButton::None;
}

// The layout the renderers draw with: the slot's, or Both Screens in place of
// a composite one while the frontend shows both eyes
// (LibretroViews_EffectiveLayout). Called when the slot, its layout or the
// frontend's views status changes.
static void libretro_apply_screen_layout()
{
	const LibretroScreenLayout layout = LibretroViews_EffectiveLayout(s_screen_layouts[s_screen_layout_index], s_views_status);
	if (layout == LibretroDRC_Layout())
		return;

	libretro_set_screen_state(kLibretroScreenLayoutMask, (uint32)layout);
	const bool padVisible = layout != LibretroScreenLayout::Tv;
	ActiveSettings::SetLibretroDisplayDRCOverride(padVisible);
	WindowSystem::GetWindowInfo().pad_open = padVisible;
}

// Every retro_run, before the GPU thread is let go for the next frame: whether
// the frontend lays out views, and whether it shows both eyes, which turns the
// composite layouts into Both Screens. The answer can change at any time - the
// frontend's stereo mode, its video driver, a headset.
static void libretro_update_video_views_status()
{
	unsigned status = 0;
	if (s_views_status_supported && !environ_cb(RETRO_ENVIRONMENT_GET_VIDEO_VIEWS_STATUS, &status))
	{
		s_views_status_supported = false;
		status = 0;
	}
	if (status == s_views_status)
		return;
	libretro_log(RETRO_LOG_INFO, "video views: presents=%d stereo=%d headset=%d\n",
		(status & RETRO_VIDEO_VIEWS_STATUS_PRESENTS) ? 1 : 0,
		(status & RETRO_VIDEO_VIEWS_STATUS_STEREO) ? 1 : 0,
		(status & RETRO_VIDEO_VIEWS_STATUS_HMD) ? 1 : 0);
	s_views_status = status;
	libretro_apply_screen_layout();
}

// Right before a frame of width x height goes to the frontend: the map of the
// screens in it, every run as the API asks, while the frontend lays out views.
// An empty map, once, when it stops, when the frame has no screens to describe,
// or when the frame is not the size its screens were published for (resized on
// the GPU thread since; the next frame is described again).
static void libretro_send_video_views(uint32_t width, uint32_t height)
{
	retro_video_view views[2];
	unsigned count = 0;
	if (s_views_status & RETRO_VIDEO_VIEWS_STATUS_PRESENTS)
	{
		const LibretroFrameScreens frame = s_frame_screens.Load();
		if (frame.width == width && frame.height == height)
			count = LibretroViews_BuildMap(frame, views);
	}
	if (count)
	{
		retro_video_views map{};
		map.views = views;
		map.num_views = count;
		const bool accepted = environ_cb(RETRO_ENVIRONMENT_SET_VIDEO_VIEWS, &map);
		if (!accepted && !s_views_map_rejected)
			libretro_log(RETRO_LOG_ERROR, "the frontend refused a video views map of %u views (%ux%u)\n", count, width, height);
		s_views_map_rejected = !accepted;
		s_views_map_sent = true;
	}
	else if (s_views_map_sent)
	{
		retro_video_views none{};
		environ_cb(RETRO_ENVIRONMENT_SET_VIDEO_VIEWS, &none);
		s_views_map_sent = false;
		s_views_map_rejected = false;
	}
}

// With each frame the GPU thread signals: what it shows, from the layout it was
// drawn with and its size.
static void libretro_publish_frame_screens(uint32_t width, uint32_t height)
{
	uint32_t tvW, tvH, padW, padH;
	libretro_screen_size(false, tvW, tvH);
	libretro_screen_size(true, padW, padH);
	const uint32 state = LibretroDRC_State();
	s_frame_screens.Store(LibretroViews_FrameScreens(LibretroDRC_Layout(state), LibretroDRC_Swapped(state),
		width, height, tvW, tvH, padW, padH));
}

// Both conversion options are pointless without a destination - the title is
// a .wua with everything installed in it already, or nothing the core may
// write to is free - so they come off
// the menu entirely, and the help text of the one that remains visible in the
// .opt file says why.
static void libretro_update_convert_visibility()
{
	if (!environ_cb)
		return;
	// Nothing in here is actionable while a conversion is running: it is the
	// only thing the core is doing, and it cannot be pointed somewhere else
	// halfway through.
	const bool available = !s_wua_destinations.empty() && !s_convert_mode.load();
	for (const char* key : {"cemu_wua_output_dir", "cemu_convert_to_wua"})
	{
		struct retro_core_option_display display{key, available};
		environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &display);
	}
}

// The emulated add-ons (Skylanders' portal, Disney Infinity's base, LEGO
// Dimensions' toy pad): each option shown only while one of its games is
// loaded (NNshi), by the base title's ID (libretro_addon_titles.h)
static void libretro_update_addon_visibility()
{
	if (!environ_cb)
		return;
	static std::string s_checked_path;
	static TitleId s_base_title = 0;
	if (s_checked_path != s_game_path)
	{
		s_checked_path = s_game_path;
		s_base_title = 0;
		if (!s_game_path.empty())
		{
			TitleInfo title(_utf8ToPath(s_game_path));
			if (title.IsValid() && !CafeTitleList::FindBaseTitleId(title.GetAppTitleId(), s_base_title))
				s_base_title = title.GetAppTitleId();
		}
	}
	const auto has = [](std::span<const uint64_t> ids) {
		return s_base_title != 0 && std::find(ids.begin(), ids.end(), s_base_title) != ids.end();
	};
	const std::pair<const char*, bool> addons[] = {
		{"cemu_emulate_skylander_portal", has(kSkylandersTitleIds)},
		{"cemu_emulate_infinity_base", has(kDisneyInfinityTitleIds)},
		{"cemu_emulate_dimensions_toypad", has(kLegoDimensionsTitleIds)},
	};
	for (const auto& [key, shown] : addons)
	{
		struct retro_core_option_display display{key, shown};
		environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &display);
	}
}

static void libretro_update_screen_layout_visibility()
{
	if (!environ_cb)
		return;
	for (unsigned i = 0; i < kMaxScreenLayouts; ++i)
	{
		char key[32];
		snprintf(key, sizeof(key), "cemu_screen_layout%u", i + 1);
		struct retro_core_option_display display{key, i < s_screen_layout_count};
		environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &display);
	}
}

// The frontend calls this when it is about to show the options - opening the
// menu, or right after a value changed - which is the moment the layout slots
// above the configured count have to disappear. Pushing SET_CORE_OPTIONS_DISPLAY
// when the count changes is not enough on its own: the menu is built from what
// the frontend knows at the time it builds it.
static void libretro_handle_install_requests();
static void libretro_update_pack_visibility();

static bool RETRO_CALLCONV libretro_update_options_display()
{
	libretro_handle_install_requests();

	if (const char* v = libretro_get_option_value("cemu_number_of_screen_layouts"))
	{
		const int n = atoi(v);
		if (n >= 1 && n <= (int)kMaxScreenLayouts)
			s_screen_layout_count = (unsigned)n;
	}
	libretro_update_screen_layout_visibility();

	// Where the destinations are worked out. Doing it at load meant a snapshot
	// that went stale - a tree mounted afterwards was never seen - and it spent
	// the time whether or not anyone was going to look. Here it happens when the
	// frontend is about to draw the options, and not otherwise. libretro has no
	// signal for entering one submenu rather than another, so this is as narrow
	// as it gets: opening Core Options, not every frame and not every boot.
	if (!s_convert_mode.load())
		libretro_collect_wua_destinations();
	libretro_update_convert_visibility();
	libretro_update_pack_visibility();
	libretro_update_addon_visibility();
	return true;
}

static void libretro_read_screen_layout_options()
{
	static const LibretroScreenLayout defaults[kMaxScreenLayouts] = {
		LibretroScreenLayout::Tv,
		LibretroScreenLayout::GamePad,
		LibretroScreenLayout::SideBySide,
		LibretroScreenLayout::TopBottom,
		LibretroScreenLayout::PictureInPicture,
	};

	unsigned count = 2;
	if (const char* v = libretro_get_option_value("cemu_number_of_screen_layouts"))
	{
		const int n = atoi(v);
		if (n >= 1 && n <= (int)kMaxScreenLayouts)
			count = (unsigned)n;
	}
	s_screen_layout_count = count;

	for (unsigned i = 0; i < kMaxScreenLayouts; ++i)
	{
		char key[32];
		snprintf(key, sizeof(key), "cemu_screen_layout%u", i + 1);
		s_screen_layouts[i] = libretro_parse_screen_layout(libretro_get_option_value(key), defaults[i]);
	}

	// A count lowered under the slot the core is on leaves it out of range;
	// start again from the first rather than from something the user cannot
	// see any more.
	if (s_screen_layout_index >= s_screen_layout_count)
		s_screen_layout_index = 0;

	const LibretroLayoutButton previousButton = s_next_layout_button;
	s_next_layout_button = libretro_parse_layout_button(libretro_get_option_value("cemu_next_screen_layout_button"));
	if (s_next_layout_button != previousButton && log_cb)
	{
		// Says what the core is watching for, so a report of "the shortcut does
		// nothing" can be told apart from the option never reaching the core.
		const char* name = "nothing";
		switch (s_next_layout_button)
		{
		case LibretroLayoutButton::None: break;
		case LibretroLayoutButton::SelectL3: name = "Select + L3"; break;
		case LibretroLayoutButton::SelectR3: name = "Select + R3"; break;
		case LibretroLayoutButton::AllShoulders: name = "L + R + L2 + R2 + L3 + R3"; break;
		case LibretroLayoutButton::KeyTab: name = "the Tab key"; break;
		}
		libretro_log(RETRO_LOG_INFO, "next screen layout is on %s\n", name);
	}

	libretro_update_screen_layout_visibility();
	libretro_apply_screen_layout();
}

static void libretro_next_screen_layout()
{
	if (s_screen_layout_count == 0)
		return;

	s_screen_layout_index = (s_screen_layout_index + 1) % s_screen_layout_count;
	// Nothing to redraw differently when the next slot holds the same layout;
	// libretro_apply_screen_layout returns early on its own.
	libretro_apply_screen_layout();

	libretro_log(RETRO_LOG_INFO, "screen layout %u of %u (%s)\n",
		s_screen_layout_index + 1, s_screen_layout_count,
		libretro_screen_layout_name(s_screen_layouts[s_screen_layout_index]));
}

static void libretro_start_wua_conversion(TitleId baseTitleId, const fs::path& gamePath);
static bool libretro_stop_title();
static void libretro_prepare_and_launch_title(uint64 launchTitleId = 0);
static void libretro_create_renderer();
static void libretro_set_convert_status(std::string text, int progress = -1);
static void libretro_request_install();
static bool libretro_request_uninstall();
static bool libretro_request_install_game();
static bool libretro_request_uninstall_game();

// What the conversion has to read, in bytes: the base title plus whatever
// update and DLC go into the same archive. A .wua ends up smaller than that -
// it is compressed and no longer encrypted - so it is a safe floor to ask the
// destination for. Directories are walked; a path the local file system cannot
// see contributes nothing, which is the SAF case and is handled by the caller.
static uintmax_t libretro_title_input_size(const std::vector<TitleInfo*>& titles)
{
	uintmax_t total = 0;
	for (const TitleInfo* title : titles)
	{
		if (!title)
			continue;
		const fs::path path = title->GetPath();
		if (FileStream::IsRegularFile(path))
		{
			total += FileStream::FileSize(path).value_or(0);
			continue;
		}
		auto walk = [&](auto& self, const fs::path& dir) -> void {
			for (FileStream::Dir d(dir); d.Next();)
			{
				if (d.IsDirectory())
					self(self, d.Path());
				else
					total += d.Size();
			}
		};
		walk(walk, path);
	}
	return total;
}

// Acting on the conversion switch. The conversion runs in this same process,
// beside the title rather than instead of it, so nothing has to be written down
// and picked up on a later run.
//
// Called from the option handler, which is the frontend's thread, and returns
// as soon as the work is handed to the conversion thread.
static void libretro_request_conversion()
{
	if (s_convert_mode.load() || !s_game_loaded || s_game_path.empty())
		return;

	libretro_log(RETRO_LOG_INFO, "conversion requested - the title keeps running\n");

	// The title is left running. It and the conversion both read the same
	// files and neither writes them, so the reads do not conflict; what they do
	// share is memory and a core's worth of CPU, and on a machine short of
	// either this will be felt in both.
	s_convert_finished = false;
	s_convert_cancel = false;
	s_convert_mode.store(true);
	libretro_set_convert_status("Preparing...");
	// The submenu is not something to reach into while this is running.
	libretro_update_convert_visibility();

	const fs::path gamePath = _utf8ToPath(s_game_path);
	TitleInfo launchTitle{gamePath};
	TitleId baseTitleId;
	if (!launchTitle.IsValid() || !CafeTitleList::FindBaseTitleId(launchTitle.GetAppTitleId(), baseTitleId))
	{
		libretro_set_convert_status("Conversion failed: the title could not be identified");
		s_convert_finished = true;
		return;
	}

	libretro_start_wua_conversion(baseTitleId, gamePath);
}

// The two options the game profile owns, and the reason they are not applied
// with the rest.
//
// gameProfile_load() runs inside CafeSystem::PrepareForegroundTitle, and it
// begins with ResetOptional(), which puts accurate shader mul and the thread
// quantum (and shader fast math, which only the Metal renderer reads) back to
// their defaults - and then copies the quantum
// into ppcThreadQuantum. Applying them before the launch, which is where every
// other option is applied from, meant the profile overwrote them a moment
// later: the option moved the value and the title ran with the default anyway.
//
// So they are applied twice, and both are needed. Here, called from the launch
// after the profile has loaded, is what makes them hold for the run. From
// libretro_apply_core_options is what makes a change take effect mid-title,
// where no profile load follows.
static void libretro_apply_profile_options()
{
	// Auto leaves the game profile's value, as standalone, which has this per
	// game only: On by default overrode the profiles that turn it off
	// (Super Mario 3D World, Captain Toad, Xenoblade Chronicles X; NNshi)
	if (const char* v = libretro_get_option_value("cemu_accurate_shader_mul"))
	{
		bool enabled;
		if (!libretro_iequals(v, "auto") && libretro_parse_enabled_disabled(v, enabled) && g_current_game_profile)
			g_current_game_profile->SetAccurateShaderMul(enabled ? AccurateShaderMulOption::True : AccurateShaderMulOption::False);
	}

	// Set through the variable rather than the profile: gameProfile_load is what
	// copies the profile's quantum into it, and that has already happened by the
	// time this runs.
	if (const char* v = libretro_get_option_value("cemu_thread_quantum"))
	{
		const int quantum = atoi(v);
		if (quantum >= 1000 && quantum <= 536870912)
		{
			extern uint32 ppcThreadQuantum;
			ppcThreadQuantum = (uint32)quantum;
		}
	}
}

// Installing and uninstalling are requests. The switch stays on while the
// request is being carried out - until installing is done, until the game is
// closed for uninstalling - so that it does not read Off right after being
// switched on, as if nothing had happened (Shoegzer); a request that cannot
// be carried out puts it straight back. Called from the menu's display
// callback too, so that Install Content starts there and then rather than
// when the menu is closed.
static bool s_install_switch_on = false;
static bool s_uninstall_switch_on = false;
static bool s_install_game_switch_on = false;
static bool s_uninstall_game_switch_on = false;

static void libretro_handle_install_requests()
{
	if (const char* v = libretro_get_option_value("cemu_install_titles"); v && libretro_iequals(v, "enabled") && !s_install_switch_on)
	{
		if (s_convert_mode.load())
			libretro_show_message(RETRO_LOG_WARN, 4000, "Not installing: a conversion or an install is still running");
		else if (!s_cafe_system_initialized)
			libretro_show_message(RETRO_LOG_WARN, 4000, "Not installing: the emulator has not started yet");
		else
		{
			s_install_switch_on = true;
			libretro_request_install();
		}
		if (!s_install_switch_on)
			libretro_set_option_value("cemu_install_titles", "disabled");
	}
	if (const char* v = libretro_get_option_value("cemu_uninstall_titles"); v && libretro_iequals(v, "enabled") && !s_uninstall_switch_on)
	{
		s_uninstall_switch_on = libretro_request_uninstall();
		if (!s_uninstall_switch_on)
			libretro_set_option_value("cemu_uninstall_titles", "disabled");
	}
	if (const char* v = libretro_get_option_value("cemu_install_game"); v && libretro_iequals(v, "enabled") && !s_install_game_switch_on)
	{
		if (s_convert_mode.load())
			libretro_show_message(RETRO_LOG_WARN, 4000, "Not installing: a conversion or an install is still running");
		else if (!s_cafe_system_initialized)
			libretro_show_message(RETRO_LOG_WARN, 4000, "Not installing: the emulator has not started yet");
		else
			s_install_game_switch_on = libretro_request_install_game();
		if (!s_install_game_switch_on)
			libretro_set_option_value("cemu_install_game", "disabled");
	}
	if (const char* v = libretro_get_option_value("cemu_uninstall_game"); v && libretro_iequals(v, "enabled") && !s_uninstall_game_switch_on)
	{
		s_uninstall_game_switch_on = libretro_request_uninstall_game();
		if (!s_uninstall_game_switch_on)
			libretro_set_option_value("cemu_uninstall_game", "disabled");
	}
}

// Uninstall Content off: its request is carried out once the title stops,
// at a close or a reset
static void libretro_reset_uninstall_switch()
{
	s_uninstall_switch_on = false;
	if (const char* v = libretro_get_option_value("cemu_uninstall_titles"); v && libretro_iequals(v, "enabled"))
		libretro_set_option_value("cemu_uninstall_titles", "disabled");
	s_uninstall_game_switch_on = false;
	if (const char* v = libretro_get_option_value("cemu_uninstall_game"); v && libretro_iequals(v, "enabled"))
		libretro_set_option_value("cemu_uninstall_game", "disabled");
}

// Both switches off: at the end of an install, when the game is closed, and
// at load, for a switch the frontend saved as on because it was closed while
// a request was still being carried out
static void libretro_reset_install_switches()
{
	s_install_switch_on = false;
	if (const char* v = libretro_get_option_value("cemu_install_titles"); v && libretro_iequals(v, "enabled"))
		libretro_set_option_value("cemu_install_titles", "disabled");
	s_install_game_switch_on = false;
	if (const char* v = libretro_get_option_value("cemu_install_game"); v && libretro_iequals(v, "enabled"))
		libretro_set_option_value("cemu_install_game", "disabled");
	libretro_reset_uninstall_switch();
}

static void libretro_publish_core_options(retro_environment_t cb, bool withReplacements = true);

// The account picked in the options, for the next title start; 0 for none.
static uint32 s_pending_account = 0;
static std::atomic_bool s_name_entry_requested{false};

// An account as the lists show it: its name and persistent id. The first
// account Cemu creates is named "default"; it is shown as Default.
static std::string libretro_account_label(const Account& account)
{
	std::string name = boost::nowide::narrow(std::wstring(account.GetMiiName()));
	if (name == "default")
		name = "Default";
	return fmt::format("{} ({:08x})", name, account.GetPersistentId());
}

// Neither the account picked for the next start nor the one in use now: the
// running title may still write to that one.
static bool libretro_account_removable(uint32 persistentId)
{
	return persistentId != s_pending_account && persistentId != GetConfig().account.m_persistent_id;
}

// cemu_log_thread_time; the logging itself is further down, next to retro_run.
static bool s_log_thread_time = false;

static void libretro_apply_account_name_file(bool readNames);

static void libretro_apply_core_options()
{
	libretro_handle_install_requests();

	// Create Account is a request, like the conversion switch: the account is
	// made, the lists are published again with it, Active Account is set to
	// it, and the switch goes back off.
	if (const char* v = libretro_get_option_value("cemu_create_account"); v && s_initialized && !strcmp(v, "enabled"))
	{
		uint32 persistentId = GetConfig().account.m_persistent_id;
		if (Account::HasFreeAccountSlots())
		{
			const uint32 newId = Account::GetNextPersistentId();
			const std::wstring name = fmt::format(L"Player {}", Account::GetAccounts().size() + 1);
			Account account(newId, name);
			if (const auto error = account.Save())
				libretro_log(RETRO_LOG_ERROR, "could not create the account: %s\n", error.message().c_str());
			else
			{
				libretro_log(RETRO_LOG_INFO, "created account %08x\n", newId);
				persistentId = newId;
			}
		}
		Account::RefreshAccounts();
		libretro_apply_account_name_file(true);
		libretro_publish_core_options(environ_cb);
		libretro_set_option_value("cemu_account", fmt::format("{:08x}", persistentId).c_str());
		libretro_set_option_value("cemu_create_account", "disabled");
	}

	// The account the next title start runs as. The pick waits for that start
	// (libretro_prepare_and_launch_title): set at once, a running title's
	// saves would go to the new account from then on.
	if (const char* v = libretro_get_option_value("cemu_account"); v && s_initialized)
	{
		const uint32 persistentId = (uint32)strtoul(v, nullptr, 16);
		if (Account::GetAccount(persistentId).GetPersistentId() == persistentId && s_pending_account != persistentId)
		{
			s_pending_account = persistentId;
			// Remove an Account leaves out the picked account, so its list
			// follows the pick (Shoegzer: switched back to the first account,
			// the one picked before was still missing from it).
			libretro_publish_core_options(environ_cb);
		}
	}

	// Rename Active Account is a request as well: the entry opens with the next
	// frame (libretro_update_name_entry) and the option goes back off.
	if (const char* v = libretro_get_option_value("cemu_rename_account"); v && s_initialized && !strcmp(v, "enabled"))
	{
		libretro_set_option_value("cemu_rename_account", "disabled");
		s_name_entry_requested = true;
	}

	// Remove an Account is a request too: the account's folder goes, the list
	// is published again without it, and the option goes back to Nothing.
	if (const char* v = libretro_get_option_value("cemu_remove_account"); v && s_initialized && strcmp(v, "disabled") != 0)
	{
		const uint32 persistentId = (uint32)strtoul(v, nullptr, 16);
		if (Account::GetAccount(persistentId).GetPersistentId() == persistentId && libretro_account_removable(persistentId))
		{
			if (!FileStream::RemoveAll(Account::GetFileName(persistentId).parent_path()))
				libretro_log(RETRO_LOG_ERROR, "could not remove account %08x\n", persistentId);
			else
				libretro_log(RETRO_LOG_INFO, "removed account %08x\n", persistentId);
			// And its saves, as the console deletes a user's: each title keeps
			// them in usr/save/<id high>/<id low>/user/<persistent id>.
			const std::string userDir = fmt::format("{:08x}", persistentId);
			const fs::path saveRoot = ActiveSettings::GetMlcPath("usr/save");
			int removedSaves = 0;
			for (FileStream::Dir high(saveRoot); high.Next();)
			{
				if (!high.IsDirectory() || high.Name() == "system")
					continue;
				for (FileStream::Dir low(high.Path()); low.Next();)
				{
					const fs::path dir = low.Path() / "user" / userDir;
					if (FileStream::IsDirectory(dir) && FileStream::RemoveAll(dir))
						removedSaves++;
				}
			}
			libretro_log(RETRO_LOG_INFO, "removed the save data of account %08x in %d titles\n", persistentId, removedSaves);
			Account::RefreshAccounts();
			// its line leaves account_name.txt now, not at the next title
			// start (Shoegzer: removed an account, closed, the line was there)
			libretro_apply_account_name_file(true);
		}
		libretro_publish_core_options(environ_cb);
		libretro_set_option_value("cemu_remove_account", "disabled");
	}

	if (const char* v = libretro_get_option_value("cemu_stick_deadzone_p1"))
		s_stick_deadzone[0].store(std::clamp(atoi(v), 0, 50) / 100.0f, std::memory_order_relaxed);
	if (const char* v = libretro_get_option_value("cemu_stick_deadzone_p2"))
		s_stick_deadzone[1].store(std::clamp(atoi(v), 0, 50) / 100.0f, std::memory_order_relaxed);

	if (const char* v = libretro_get_option_value("cemu_rumble_strength"))
	{
		const int percent = std::clamp(atoi(v), 0, 100);
		s_rumble_strength.store((uint16_t)(percent * 0xFFFF / 100), std::memory_order_relaxed);
	}

	// The conversion switch is not a setting, it is a request, and it is acted
	// on here rather than remembered: the conversion starts in this same process
	// and the switch goes straight back off, so nothing about it is ever written
	// to the .opt file - there is no next run for it to survive into.
	// Without a destination the option is not declared (publish), and asking
	// RetroArch for it only puts "Invalid value" in its log (sco8487)
	if (!s_convert_mode.load() && !s_wua_destinations.empty())
	{
		if (const char* v = libretro_get_option_value("cemu_convert_to_wua"))
		{
			if (libretro_iequals(v, "enabled"))
			{
				libretro_set_option_value("cemu_convert_to_wua", "disabled");
				// Between the menu being drawn and the switch being acted on,
				// the destination may have gone - unmounted, filled up, or now
				// holding the .wua this would write. Ask again rather than
				// starting a conversion that cannot finish.
				libretro_collect_wua_destinations(true);
				if (s_wua_destinations.empty())
				{
					libretro_show_message(RETRO_LOG_ERROR, 6000,
						fmt::format("Cannot convert: {}", s_wua_unavailable_reason.empty()
							? std::string("no destination is available") : s_wua_unavailable_reason));
					libretro_update_convert_visibility();
					return;
				}
				libretro_request_conversion();
				return;
			}
		}
	}

	if (!environ_cb)
		return;

	auto& cfg = GetConfig();

	// Logging. Save logging is low-volume (a handful of lines per save) and is
	// the only view we have into a title's save path on someone else's device,
	// so it is always on. File-access logging is not: a title opens thousands
	// of files while loading, so it stays behind an option, for tracking down a
	// stuck save or a file the emulator cannot find.
	{
		uint64 logFlags = cfg.log_flag.GetValue() | cemuLog_getFlag(LogType::Save);
		if (const char* v = libretro_get_option_value("cemu_log_filesystem"))
		{
			bool b;
			if (libretro_parse_enabled_disabled(v, b) && b)
				logFlags |= cemuLog_getFlag(LogType::CoreinitFile);
		}
		// Thread synchronisation: what a title's thread is waiting on. The only
		// way to tell a title that stopped asking the emulator for anything -
		// a save that never starts, a loading screen that never ends - from one
		// that is merely slow, since a blocked thread makes no calls at all.
		if (const char* v = libretro_get_option_value("cemu_log_thread_sync"))
		{
			bool b;
			if (libretro_parse_enabled_disabled(v, b) && b)
			{
				logFlags |= cemuLog_getFlag(LogType::CoreinitThreadSync);
				logFlags |= cemuLog_getFlag(LogType::CoreinitThread);
			}
		}
		// System APIs: what a title asks the *system* for. A stuck save that makes
		// no FS call at all is usually waiting on something else - an error
		// dialog, the software keyboard, a Miiverse or ACP operation - and none
		// of that was traceable, because 240 of the emulator's ~1100 HLE exports
		// are registered as LogType::Placeholder, which is never enabled. This
		// covers those (now LogType::SysApi) plus the system modules that do have
		// a log type, without the per-frame coreinit traffic, so the log stays
		// small enough to attach to a bug report.
		if (const char* v = libretro_get_option_value("cemu_log_system_api"))
		{
			bool b;
			if (libretro_parse_enabled_disabled(v, b) && b)
			{
				logFlags |= cemuLog_getFlag(LogType::SysApi);
				logFlags |= cemuLog_getFlag(LogType::UnsupportedAPI);
				logFlags |= cemuLog_getFlag(LogType::APIErrors);
				logFlags |= cemuLog_getFlag(LogType::CoreinitLogging); // OSReport: the title's own output
				logFlags |= cemuLog_getFlag(LogType::ProcUi);
				logFlags |= cemuLog_getFlag(LogType::SWKBD);
				logFlags |= cemuLog_getFlag(LogType::NN_OLV);
				logFlags |= cemuLog_getFlag(LogType::NN_BOSS);
				logFlags |= cemuLog_getFlag(LogType::NN_SL);
				logFlags |= cemuLog_getFlag(LogType::NN_AOC);
				logFlags |= cemuLog_getFlag(LogType::NN_FP);
				logFlags |= cemuLog_getFlag(LogType::NN_PDM);
			}
		}
		// Texture memory: what the decoded textures are costing, and how much
		// of that is BC that the device could not sample. Its own switch
		// because it is the only way to answer that on a phone - the numbers
		// are meaningless from a desktop, where the fallback never runs. See
		// issue #22.
#ifdef ENABLE_VULKAN
		// The flag lives in the Vulkan renderer, which is where the narrow BC1
		// fallback is; a build without it has nothing to set.
		if (const char* v = libretro_get_option_value("cemu_bc1_16bit"))
		{
			bool b;
			if (libretro_parse_enabled_disabled(v, b))
				g_libretroNarrowBC1 = b;
		}
#endif
		if (const char* v = libretro_get_option_value("cemu_render_ahead"))
		{
			bool b;
			if (libretro_parse_enabled_disabled(v, b))
				s_render_ahead = b;
		}
		if (const char* v = libretro_get_option_value("cemu_log_audio"))
		{
			bool b;
			if (libretro_parse_enabled_disabled(v, b))
				LibretroAudioAPI::SetStatsLogging(b);
		}

		if (const char* v = libretro_get_option_value("cemu_log_thread_time"))
		{
			bool b;
			if (libretro_parse_enabled_disabled(v, b))
				s_log_thread_time = b;
		}

		if (const char* v = libretro_get_option_value("cemu_log_texture_memory"))
		{
			bool b;
			if (libretro_parse_enabled_disabled(v, b) && b)
				logFlags |= cemuLog_getFlag(LogType::TextureCache);
		}
		// What a title asks padscore and vpad for, and what it is told. A
		// switch of its own rather than part of the system API one because
		// WPADRead and KPADRead are logged per call, so this is a line per
		// channel per frame - fine for the few seconds it takes to see whether
		// a title probed for a Wii Remote and what it found, which is the one
		// question a controller report cannot answer without it. See issue #24.
		if (const char* v = libretro_get_option_value("cemu_log_input_api"))
		{
			bool b;
			if (libretro_parse_enabled_disabled(v, b) && b)
				logFlags |= cemuLog_getFlag(LogType::InputAPI);
		}
		cemuLog_setActiveLoggingFlags(logFlags);

		// Where those lines end up. On is what it has always been - log.txt in
		// the user data folder - and off hands them to the frontend, which has
		// a log of its own and its own switch for writing that to disk.
		bool toFile = true;
		if (const char* v = libretro_get_option_value("cemu_dump_shaders"))
		{
			bool dump = false;
			libretro_parse_enabled_disabled(v, dump);
			if (dump)
			{
				// LatteShader_DumpShader writes into it without creating it.
				FileStream::CreateDirectories(ActiveSettings::GetUserDataPath("dump/shaders"));
			}
			ActiveSettings::EnableDumpShaders(dump);
		}
		if (const char* v = libretro_get_option_value("cemu_log_to_file"))
			libretro_parse_enabled_disabled(v, toFile);
		libretro_set_log_to_file(toFile);
	}

	// Cemu's notifications are shown by the frontend (retro_run takes them
	// from LatteOverlay); its own overlay is not built in this core.
	cfg.notification.position = ScreenPosition::kDisabled;

	if (const char* v = libretro_get_option_value("cemu_show_game_fps"))
	{
		bool b;
		if (libretro_parse_enabled_disabled(v, b))
			s_show_game_fps = b;
	}

	// Async shader compilation
	if (const char* v = libretro_get_option_value("cemu_async_shader_compile"))
	{
		bool b;
		if (libretro_parse_enabled_disabled(v, b))
			cfg.async_compile = b;
	}

	// Accurate Barriers (Vulkan), standalone's option; read at each draw
	if (const char* v = libretro_get_option_value("cemu_vk_accurate_barriers"))
	{
		bool b;
		if (libretro_parse_enabled_disabled(v, b))
			cfg.vk_accurate_barriers = b;
	}

	// GX2DrawDone sync
	if (const char* v = libretro_get_option_value("cemu_gx2drawdone_sync"))
	{
		bool b;
		if (libretro_parse_enabled_disabled(v, b))
			cfg.gx2drawdone_sync = b;
	}

	// Audio Channels: what AVM reports for the TV, and so what AX mixes for
	if (const char* v = libretro_get_option_value("cemu_audio_channels"))
	{
		if (libretro_iequals(v, "mono")) cfg.tv_channels = kMono;
		else if (libretro_iequals(v, "surround")) cfg.tv_channels = kSurround;
		else cfg.tv_channels = kStereo;
	}

	// GamePad Motion, on or off as the option changes
	if (const char* v = libretro_get_option_value("cemu_gamepad_motion"))
		libretro_set_motion(libretro_iequals(v, "enabled"));
	if (const char* v = libretro_get_option_value("cemu_gamepad_motion_filter"))
		libretro_set_motion_exact(libretro_iequals(v, "exact"));

	// Wii Remote Motion and Pointer, likewise
	if (const char* v = libretro_get_option_value("cemu_wiimote_motion"))
		libretro_set_remote_motion(libretro_iequals(v, "enabled"));
	if (const char* v = libretro_get_option_value("cemu_wiimote_pointer"))
		libretro_set_remote_pointer(libretro_iequals(v, "ir") ? LibretroRemotePointer::Ir
			: libretro_iequals(v, "disabled") ? LibretroRemotePointer::Disabled
			: LibretroRemotePointer::Pointer);

	// Console language
	if (const char* v = libretro_get_option_value("cemu_console_language"))
	{
		auto lang = libretro_parse_console_language(v);
		if (lang.has_value())
			cfg.console_language = lang.value();
	}

	// Fullscreen Scaling was an option once, but did nothing here: the frame
	// handed over is the TV picture's own size, so there are no borders to keep
	// or stretch away - the aspect is RetroArch's (Video > Scaling).
	cfg.fullscreen_scaling = kKeepAspectRatio;

	// CPU mode & precompiled shaders (ActiveSettings overrides)
	const char* cpuModeValue = libretro_get_option_value("cemu_cpu_mode");
	ActiveSettings::SetLibretroCPUModeOverride(libretro_parse_cpu_mode(cpuModeValue));
	// Read once at game start by OSSchedulerBegin() and PPCRecompiler_init(), so a
	// change here only takes effect on the next content load.
	LaunchSettings::SetForceMultiCoreInterpreter(libretro_is_multicore_interpreter(cpuModeValue));
	ActiveSettings::SetLibretroPrecompiledShadersOverride(libretro_parse_precompiled_shaders(libretro_get_option_value("cemu_precompiled_shaders")));

	// Screen layouts
	libretro_read_screen_layout_options();
	if (const char* v = libretro_get_option_value("cemu_drc_position"))
		libretro_set_screen_state(kLibretroScreenSwapped, libretro_drc_iequals(v, "swapped") ? kLibretroScreenSwapped : 0);

	// Internal resolution, as a factor applied to screen-shaped render targets
	// (see g_libretroRenderScale). This used to write the chosen size into
	// WindowSystem's window size instead, which did nothing of the sort: that
	// size only feeds LatteRenderTarget_getScreenImageArea, the rectangle the
	// finished image is blitted into. Shrinking it would have drawn the frame
	// into a corner of the output rather than rendering fewer pixels, and
	// growing it did nothing at all - so the window stays at the output size
	// and the scale does the work.
	if (const char* v = libretro_get_option_value("cemu_internal_resolution"))
	{
		unsigned newWidth, newHeight;
		if (libretro_parse_internal_resolution(v, newWidth, newHeight))
		{
			extern float g_libretroRenderScale;
			extern uint32 g_libretroWantedHeight;
			extern void libretro_update_render_scale();
			g_libretroWantedHeight = newHeight;
			libretro_update_render_scale();
			s_wanted_out_width = newWidth;
			s_wanted_out_height = newHeight;
			libretro_publish_tv_start_size();
			if (log_cb && g_libretroRenderScale != 1.0f)
				libretro_log(RETRO_LOG_INFO, "rendering screen-sized targets at %ux%u (%.2fx)\n",
					newWidth, newHeight, g_libretroRenderScale);
		}
	}

	// Thread quantum

	libretro_apply_profile_options();

	// USB Device emulation
	if (const char* v = libretro_get_option_value("cemu_emulate_skylander_portal"))
	{
		bool enabled;
		if (libretro_parse_enabled_disabled(v, enabled))
			cfg.emulated_usb_devices.emulate_skylander_portal = enabled;
	}
	if (const char* v = libretro_get_option_value("cemu_emulate_infinity_base"))
	{
		bool enabled;
		if (libretro_parse_enabled_disabled(v, enabled))
			cfg.emulated_usb_devices.emulate_infinity_base = enabled;
	}
	if (const char* v = libretro_get_option_value("cemu_emulate_dimensions_toypad"))
	{
		bool enabled;
		if (libretro_parse_enabled_disabled(v, enabled))
			cfg.emulated_usb_devices.emulate_dimensions_toypad = enabled;
	}
}

static void libretro_publish_core_options(retro_environment_t cb, bool withReplacements);

RETRO_API void retro_set_environment(retro_environment_t cb)
{
	environ_cb = cb;

	// Set up logging first so everything below can report what it got
	struct retro_log_callback logging;
	if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging))
		log_cb = logging.log;

	// A refusal keeps what an earlier call got. RetroArch calls
	// retro_set_environment again whenever it reads the system info - first
	// with a callback that answers almost nothing, then with its own while
	// ignoring every request - and clearing the interface there left the core
	// without rumble for good: the game turned the motor on, nothing vibrated.
	{
		struct retro_rumble_interface rumble{};
		if (cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble) && rumble.set_rumble_state)
			s_rumble_cb = rumble.set_rumble_state;
	}

	// The frontend's H.264 decoder, on the GPU where it has one, for the
	// game's movies; version 4, whose tags carry each input's identity
	// through B-picture reordering, or rh264 in the core. A refusal keeps
	// what an earlier call got, as above.
	{
		struct retro_video_decode_interface decode{};
		decode.interface_version = 4;
		if (cb(RETRO_ENVIRONMENT_GET_VIDEO_DECODE_INTERFACE, &decode) && decode.interface_version >= 4)
			H264::SetFrontendDecoder(&decode);
	}

	// The frontend's file system, before anything else looks at a path, for
	// the paths only it can reach: on Android the Play Store build reaches
	// storage through SAF, so the path handed to retro_load_game is a
	// content:// URI that no open() will take. Every other path is opened by
	// libretro-common itself, where a file can be mapped and lent rather than
	// read (vfs_hybrid: local first; the frontend for URIs, and on Android
	// after a local open fails).
	vfs_hybrid_init(cb, log_cb);

	// Started with no content, the console boots its Wii U Menu, as a Wii U
	// switched on with no disc does - when a system dump has put one in mlc01
	// (libretro_wiiu_menu_path); without one the load is refused.
	bool no_game = true;
	cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);

	// What each port can be, for the frontend's own device menu (RetroArch:
	// Controls > Port N > Device Type). Port 1 is the GamePad unless it is set
	// to the Pro Controller; the rest start empty and the user plugs in what a
	// title asks for.
	{
		static const struct retro_controller_description port1[] = {
			{"Wii U GamePad", RETRO_DEVICE_JOYPAD},
			{"Wii U GamePad + Wii Remote", RETRO_DEVICE_GAMEPAD_WIIMOTE},
			{"Wii U GamePad + Wii Remote (sideways)", RETRO_DEVICE_GAMEPAD_WIIMOTE_SIDEWAYS},
			{"Wii U Pro Controller", RETRO_DEVICE_PRO},
		};
		static const struct retro_controller_description wpad[] = {
			{"None", RETRO_DEVICE_NONE},
			{"Wii Remote", RETRO_DEVICE_WIIMOTE},
			{"Wii Remote (sideways)", RETRO_DEVICE_WIIMOTE_SIDEWAYS},
			{"Wii Remote + Nunchuk", RETRO_DEVICE_WIIMOTE_NUNCHUK},
			{"Wii Remote + MotionPlus", RETRO_DEVICE_WIIMOTE_MOTIONPLUS},
			{"Wii Remote + MotionPlus (sideways)", RETRO_DEVICE_WIIMOTE_MOTIONPLUS_SIDEWAYS},
			{"Wii Remote + MotionPlus + Nunchuk", RETRO_DEVICE_WIIMOTE_MOTIONPLUS_NUNCHUK},
			{"Wii U Pro Controller", RETRO_DEVICE_PRO},
			{"Classic Controller", RETRO_DEVICE_CLASSIC},
		};
		static const struct retro_controller_info ports[] = {
			{port1, (unsigned)std::size(port1)},
			{wpad, (unsigned)std::size(wpad)},
			{wpad, (unsigned)std::size(wpad)},
			{wpad, (unsigned)std::size(wpad)},
			{nullptr, 0},
		};
		static_assert(std::size(ports) == kLibretroMaxPorts + 1);
		cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void*)ports);
	}

	// Set up core options (matching danprice/Cemu-Libretro Windows core where applicable)
	libretro_publish_core_options(cb);

	{
		struct retro_core_options_update_display_callback update_display{libretro_update_options_display};
		cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK, &update_display);
	}
}

// Published from retro_set_environment, and again from retro_load_game once
// the destinations for a conversion are known - the option list carries them,
// and they depend on the content.
//
// The definitions themselves live in libretro_core_options.h, in the layout
// libretro's Crowdin scripts read: that is where the English texts are taken
// from for translation, and where libretro_core_options_intl.h - the
// translations - is generated next to. libretro_set_core_options there picks
// the frontend's language and falls back to v1 or the flat v0 list for a
// frontend that does not speak v2.
// Graphic packs as core options, the way FBNeo lists a game's DIP switches:
// when content is loaded, the packs for that title become options in their
// own category. Each pack has an Enabled/Disabled switch, off unless the pack
// enables itself - standalone's checkbox - and one option per preset group,
// shown while the pack is on and while the group has presets the other
// choices leave visible (a pack's "Advanced Settings" mode shows another set
// of presets than its normal one). Cemu activates packs when a title starts,
// so a change applies at the next load.
//
// The choices live in the .opt file only. RetroArch rewrites it keeping keys
// the loaded content does not declare, so what was picked for a game is still
// there when it is loaded again after another one; settings.xml is not used.
// The keys start with cemu_zgp_ because RetroArch writes the .opt file sorted
// by key, and this puts the part that grows with every game after the rest.
//
// A pack in customGraphicPacks that replaces a bundled one has keys of its
// own: it may have other presets than the pack it replaces. The replaced
// pack's options are still declared, hidden, so what was picked for it stays
// in the .opt file and comes back if the replacement is removed; a replacement
// seen for the first time starts from those values where it has them.
struct LibretroPackOption
{
	std::string key;
	std::string folder;      // the pack's folder under graphicPacks or customGraphicPacks
	bool custom;             // the pack is in customGraphicPacks
	bool replaced;           // a bundled pack a custom one replaces: declared, hidden, not loaded
	std::string originalKey; // for a replacement, the same option of the pack it replaces
	std::string category;    // preset group, empty for packs with a single one
	bool controlsEnable;     // the pack's Enabled/Disabled switch
	std::vector<std::string> presets;
	// The pack as loaded when the options were collected: a copy of its own,
	// not the one the running title uses, to work out which preset groups
	// the current choices leave visible.
	std::shared_ptr<GraphicPack2> pack;
};
static std::vector<LibretroPackOption> s_pack_options;
static std::deque<std::string> s_pack_option_strings;
static std::vector<retro_core_option_v2_definition> s_pack_option_defs;

// The packs the core offers: the ones compiled into it, unpacked into
// graphicPacks, and the user's own in customGraphicPacks. A folder with a
// rules.txt in customGraphicPacks takes the place of the one at the same path
// in graphicPacks - nothing of that one is loaded - so a pack developer's
// changes to a game survive the bundled set being replaced by a core update.
// withReplaced loads the replaced ones as well, only so that their options
// can be declared (see LibretroPackOption).
static void libretro_load_graphic_packs(bool withReplaced = false)
{
	GraphicPack2::ClearGraphicPacks();

	const auto packFolders = [](const fs::path& base) {
		std::vector<fs::path> folders;
		auto walk = [&](auto& self, const fs::path& dir) -> void {
			for (FileStream::Dir d(dir); d.Next();)
			{
				if (!d.IsDirectory())
					continue;
				const fs::path folder = d.Path();
				if (FileStream::Exists(folder / "rules.txt"))
					folders.push_back(folder); // a pack's own subfolders are not packs
				else
					self(self, folder);
			}
		};
		walk(walk, base);
		return folders;
	};

	const fs::path bundledBase = ActiveSettings::GetUserDataPath("graphicPacks");
	const fs::path customBase = ActiveSettings::GetUserDataPath("customGraphicPacks");
	const std::vector<fs::path> custom = packFolders(customBase);
	std::set<std::string> customPaths;
	for (const fs::path& folder : custom)
		customPaths.insert(_pathToUtf8(folder.lexically_relative(customBase).lexically_normal()));

	for (const fs::path& folder : packFolders(bundledBase))
	{
		const std::string relative = _pathToUtf8(folder.lexically_relative(bundledBase).lexically_normal());
		if (customPaths.count(relative) && !withReplaced)
		{
			// Also to the frontend's log: this runs before the title starts, and
			// log.txt only keeps what comes after that
			cemuLog_log(LogType::Force, "graphic packs: customGraphicPacks/{} replaces the bundled pack", relative);
			libretro_log(RETRO_LOG_INFO, "graphic packs: customGraphicPacks/%s replaces the bundled pack\n", relative.c_str());
			continue;
		}
		GraphicPack2::LoadGraphicPack(folder);
	}
	for (const fs::path& folder : custom)
		GraphicPack2::LoadGraphicPack(folder);
}

// A pack is identified by its folder relative to graphicPacks or
// customGraphicPacks, as upstream Cemu identifies it in settings.xml by the
// path of its rules.txt. The path = line in rules.txt is not an identity: it
// is where the pack sits in the graphic pack window's tree. A replacement in
// customGraphicPacks sits at the same relative folder as the pack it replaces.
static std::string libretro_pack_folder(const GraphicPack2& gp, bool* custom = nullptr)
{
	const fs::path folder = gp.GetRulesPath().parent_path().lexically_normal();
	for (const char* base : {"customGraphicPacks", "graphicPacks"})
	{
		const fs::path relative = folder.lexically_relative(ActiveSettings::GetUserDataPath(base).lexically_normal());
		if (!relative.empty() && *relative.begin() != "..")
		{
			if (custom)
				*custom = strcmp(base, "customGraphicPacks") == 0;
			return _pathToUtf8(relative.generic_string());
		}
	}
	if (custom)
		*custom = false;
	return _pathToUtf8(folder.generic_string());
}

static std::string libretro_pack_option_key(const std::string& folder, const std::string& category, bool custom)
{
	uint64 hash = 0xcbf29ce484222325ULL; // FNV-1a
	for (const char c : std::string(custom ? "custom\x1f" : "") + folder + '\x1f' + category)
	{
		hash ^= (uint8)c;
		hash *= 0x100000001b3ULL;
	}
	return fmt::format("cemu_zgp_{:016x}", hash);
}

static void libretro_collect_pack_options(const std::string& gamePath)
{
	s_pack_options.clear();
	s_pack_option_strings.clear();
	s_pack_option_defs.clear();

	// Reading the title decrypts it, and the crypto is set up by CemuCommonInit
	// only in the first retro_run; both calls are idempotent
	KeyCache_Prepare();
	AES128_init();
	// and it mounts the title, in the emulator's file system that
	// CafeSystem::Initialize sets up at the first launch in this process
	if (!s_cafe_system_initialized)
		fsc_init();
	TitleInfo title{_utf8ToPath(gamePath)};
	if (!title.IsValid())
		return;
	const TitleId titleId = TitleIdParser::MakeBaseTitleId(title.GetAppTitleId());

	libretro_load_graphic_packs(true);

	auto keep = [](std::string value) -> const char* {
		s_pack_option_strings.push_back(std::move(value));
		return s_pack_option_strings.back().c_str();
	};

	std::set<std::string> customFolders;
	for (const auto& gp : GraphicPack2::GetGraphicPacks())
	{
		bool custom = false;
		const std::string folder = libretro_pack_folder(*gp, &custom);
		if (custom)
			customFolders.insert(folder);
	}

	for (const auto& gp : GraphicPack2::GetGraphicPacks())
	{
		if (gp->IsUniversal() || !gp->ContainsTitleId(titleId))
			continue;
		bool custom = false;
		const std::string folder = libretro_pack_folder(*gp, &custom);
		const bool replaced = !custom && customFolders.count(folder);
		const bool replacement = custom && FileStream::Exists(ActiveSettings::GetUserDataPath("graphicPacks") / _utf8ToPath(folder) / "rules.txt");

		std::vector<std::string> order;
		auto categorized = gp->GetCategorizedPresets(order);
		const bool enabled = gp->IsDefaultEnabled(); // workarounds enable themselves

		// Cheats get a submenu of their own rather than coming first among the
		// graphic packs: a pack whose path is "<game>/Cheats/..."
		const std::string& virtualPath = gp->GetVirtualPath();
		const size_t firstSlash = virtualPath.find('/');
		const bool cheat = firstSlash != std::string::npos && virtualPath.compare(firstSlash + 1, 7, "Cheats/") == 0;

		// A pack without presets keeps the key its one option always had; a
		// pack with presets has its switch under a key no preset group can
		// have, since the group without a name uses the plain one
		const std::string enableCategory = order.empty() ? std::string() : std::string("\x1e" "enabled");

		auto addOption = [&](const std::string& category, bool controlsEnable, std::vector<std::string> presets) {
			const std::string keyCategory = controlsEnable ? enableCategory : category;
			LibretroPackOption option{libretro_pack_option_key(folder, keyCategory, custom), folder, custom, replaced,
				replacement ? libretro_pack_option_key(folder, keyCategory, false) : std::string(),
				category, controlsEnable, std::move(presets), gp};

			retro_core_option_v2_definition def{};
			def.key = keep(option.key);
			// The name from the pack's [Definition]: the options are the loaded
			// game's already, so the game in the path adds nothing
			const std::string name = controlsEnable ? gp->GetName() :
				fmt::format("{}: {}", gp->GetName(), category.empty() ? std::string("Preset") : category);
			def.desc = keep(name);
			def.desc_categorized = def.desc;
			def.info = gp->GetDescription().empty() ? nullptr : keep(gp->GetDescription());
			def.category_key = cheat ? "cheats" : "graphic_packs";

			size_t n = 0;
			if (controlsEnable)
			{
				def.values[n++] = {"disabled", "Disabled"};
				def.values[n++] = {"enabled", "Enabled"};
			}
			for (const std::string& preset : option.presets)
			{
				if (n + 1 >= RETRO_NUM_CORE_OPTION_VALUES_MAX)
					break;
				def.values[n].value = keep(preset);
				def.values[n].label = nullptr;
				n++;
			}
			def.values[n] = {nullptr, nullptr};

			if (controlsEnable)
				def.default_value = enabled ? "enabled" : "disabled";
			else
			{
				const std::string active = gp->GetActivePreset(category);
				const bool known = std::find(option.presets.begin(), option.presets.end(), active) != option.presets.end();
				def.default_value = keep(known ? active : option.presets.front());
			}

			s_pack_options.push_back(std::move(option));
			s_pack_option_defs.push_back(def);
		};

		addOption("", true, {});
		for (size_t i = 0; i < order.size(); i++)
		{
			// A group can list a name more than once, for presets shown under
			// different conditions; the option offers the name once and the
			// visible one of them is picked (libretro_select_pack_presets)
			std::vector<std::string> names;
			for (const auto& preset : categorized[order[i]])
				if (std::find(names.begin(), names.end(), preset->name) == names.end())
					names.push_back(preset->name);
			addOption(order[i], false, std::move(names));
		}
	}
	libretro_log(RETRO_LOG_INFO, "%u graphic pack options for title %016llx\n", (unsigned)s_pack_options.size(), (unsigned long long)titleId);

	// What collecting needed the replaced packs for is done
	libretro_load_graphic_packs();
}

// A replacement seen for the first time starts from what was picked for the
// pack it replaces, where it has that value, and disabled otherwise. The
// frontend only answers for declared keys, and it saves every declared key
// the moment the options are declared again, so this runs between a first
// declaration without the replacements and the one with them.
static void libretro_default_replacements_to_originals()
{
	for (size_t i = 0; i < s_pack_options.size(); i++)
	{
		const LibretroPackOption& option = s_pack_options[i];
		if (option.originalKey.empty())
			continue;
		retro_core_option_v2_definition& def = s_pack_option_defs[i];
		const char* original = libretro_get_option_value(option.originalKey.c_str());
		bool known = false;
		for (size_t v = 0; original && def.values[v].value; v++)
		{
			if (strcmp(def.values[v].value, original) == 0)
			{
				def.default_value = def.values[v].value;
				known = true;
				break;
			}
		}
		if (!known && option.controlsEnable)
			def.default_value = "disabled";
	}
}

// Selects in gp the presets that one pack's options name. A group can hold
// presets of the same name under different conditions - FPS++ has a set of
// FPS limits for its normal mode and another for its advanced one - and
// SetActivePreset takes the first of that name, visible or not; Cemu then
// drops an invisible selection for the group's default, which is how a
// choice came out as something else (NNshi). So once the choices are in,
// each group whose selection is hidden moves to the visible preset of the
// same name, until the choices stop moving one another.
static void libretro_select_pack_presets(GraphicPack2& gp, const LibretroPackOption& enableOption)
{
	std::vector<const LibretroPackOption*> groups;
	for (const LibretroPackOption& option : s_pack_options)
		if (!option.controlsEnable && option.pack == enableOption.pack)
			groups.push_back(&option);

	for (const LibretroPackOption* group : groups)
		if (const char* value = libretro_get_option_value(group->key.c_str()))
			gp.SetActivePreset(group->category, value, false);

	for (int pass = 0; pass < 4; pass++)
	{
		gp.UpdatePresetVisibility();
		std::vector<std::string> order;
		auto categorized = gp.GetCategorizedPresets(order);
		bool moved = false;
		for (const LibretroPackOption* group : groups)
		{
			const char* value = libretro_get_option_value(group->key.c_str());
			if (!value)
				continue;
			auto& presets = categorized[group->category];
			const auto active = std::find_if(presets.begin(), presets.end(), [](const auto& p) { return p->active; });
			if (active == presets.end() || (*active)->visible)
				continue;
			const auto visible = std::find_if(presets.begin(), presets.end(),
				[value](const auto& p) { return p->visible && p->name == value; });
			if (visible == presets.end())
				continue;
			(*active)->active = false;
			(*visible)->active = true;
			moved = true;
		}
		if (!moved)
			break;
	}
	gp.UpdatePresetVisibility();
	gp.ValidatePresetSelections();
}

// Replaced packs are never shown. A pack's preset groups are shown while the
// pack is on, and while the choices made leave the group a visible preset,
// as standalone hides a group its other choices rule out.
static void libretro_update_pack_visibility()
{
	if (!environ_cb)
		return;
	for (const LibretroPackOption& enableOption : s_pack_options)
	{
		if (!enableOption.controlsEnable)
			continue;
		const char* value = libretro_get_option_value(enableOption.key.c_str());
		const bool on = !enableOption.replaced && value && strcmp(value, "disabled") != 0;

		std::unordered_map<std::string, std::vector<GraphicPack2::PresetPtr>> categorized;
		if (on && enableOption.pack)
		{
			libretro_select_pack_presets(*enableOption.pack, enableOption);
			std::vector<std::string> order;
			categorized = enableOption.pack->GetCategorizedPresets(order);
		}

		for (const LibretroPackOption& option : s_pack_options)
		{
			if (option.pack != enableOption.pack)
				continue;
			bool show = !option.replaced;
			if (!option.controlsEnable)
			{
				const auto& presets = categorized[option.category];
				show = on && std::any_of(presets.begin(), presets.end(), [](const auto& p) { return p->visible; });
			}
			struct retro_core_option_display display{option.key.c_str(), show};
			environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &display);
		}
	}
}

// Sets each of the title's packs the way its options say.
static void libretro_apply_pack_options()
{
	if (s_pack_options.empty())
		return;

	for (const LibretroPackOption& option : s_pack_options)
	{
		if (!option.controlsEnable || option.replaced)
			continue; // a replaced pack is not loaded; its replacement has options of its own
		const char* value = libretro_get_option_value(option.key.c_str());
		if (!value)
			continue;
		const bool enable = strcmp(value, "disabled") != 0;

		for (const auto& gp : GraphicPack2::GetGraphicPacks())
		{
			bool custom = false;
			if (libretro_pack_folder(*gp, &custom) != option.folder || custom != option.custom)
				continue;
			gp->SetEnabled(enable);
			if (enable)
				libretro_select_pack_presets(*gp, option);
		}
	}

	for (const auto& gp : GraphicPack2::GetGraphicPacks())
	{
		gp->UpdatePresetVisibility();
		gp->ValidatePresetSelections();
	}
}

// Loads the packs and sets them up for the title about to start: the ones
// that enable themselves (workarounds), then the title's pack options. Run at
// launch and again at a reset, so a pack changed in the options applies on
// Reset as well as on the next load.
static void libretro_setup_graphic_packs()
{
	libretro_load_graphic_packs();
	for (auto& gp : GraphicPack2::GetGraphicPacks())
	{
		if (gp->IsDefaultEnabled() && !gp->IsEnabled())
			gp->SetEnabled(true);
	}
	libretro_apply_pack_options();
	libretro_log(RETRO_LOG_INFO, "Loaded %d graphic packs\n", (int)GraphicPack2::GetGraphicPacks().size());
}

static void libretro_publish_core_options(retro_environment_t cb, bool withReplacements)
{
	// Only the conversion pair is decided here, and option_defs_us outlives
	// this call, so every call starts from the array as written: a key dropped
	// or a list filled in last time must not stick.
	static const std::vector<struct retro_core_option_v2_definition> pristine(
		std::begin(option_defs_us), std::end(option_defs_us));
	std::copy(pristine.begin(), pristine.end(), option_defs_us);

	// The frontend copies what it needs, but nothing here promises when, so
	// the strings stay in the deque.
	static std::deque<std::string> storage;
	auto keep = [](std::string value) -> const char* {
		storage.push_back(std::move(value));
		return storage.back().c_str();
	};

	// Accounts: the ones on the emulated storage, which is only there once
	// retro_init has set up the paths. Before that the option is not declared
	// at all - declared with only the first account, the frontend would write
	// that over a choice of another one in the .opt file.
	const bool accountsKnown = s_initialized;
	for (struct retro_core_option_v2_definition& def : option_defs_us)
	{
		if (!def.key || strcmp(def.key, "cemu_account") != 0 || !accountsKnown)
			continue;
		size_t index = 0;
		for (const Account& account : Account::RefreshAccounts())
		{
			if (index + 2 >= RETRO_NUM_CORE_OPTION_VALUES_MAX)
				break;
			def.values[index].value = keep(fmt::format("{:08x}", account.GetPersistentId()));
			def.values[index].label = keep(libretro_account_label(account));
			++index;
		}
		def.values[index] = {nullptr, nullptr};
		break;
	}
	for (struct retro_core_option_v2_definition& def : option_defs_us)
	{
		if (!def.key || strcmp(def.key, "cemu_remove_account") != 0 || !accountsKnown)
			continue;
		size_t index = 0;
		def.values[index++] = {"disabled", nullptr};
		for (const Account& account : Account::GetAccounts())
		{
			if (index + 1 >= RETRO_NUM_CORE_OPTION_VALUES_MAX)
				break;
			if (!libretro_account_removable(account.GetPersistentId()))
				continue;
			def.values[index].value = keep(fmt::format("{:08x}", account.GetPersistentId()));
			def.values[index].label = keep(libretro_account_label(account));
			++index;
		}
		def.values[index] = {nullptr, nullptr};
		break;
	}

	// Start Conversion to WUA says why it is offered: what the conversion will
	// put into the .wua for the loaded title
	for (struct retro_core_option_v2_definition& def : option_defs_us)
	{
		if (!def.key || strcmp(def.key, "cemu_convert_to_wua") != 0 || s_wua_convert_help.empty())
			continue;
		def.info = keep(s_wua_convert_help + " The game keeps running meanwhile. An existing file is never replaced: when the name is taken, the new .wua gets a number after it.");
		break;
	}

	for (struct retro_core_option_v2_definition& def : option_defs_us)
	{
		if (!def.key || strcmp(def.key, "cemu_wua_output_dir") != 0)
			continue;

		// An option the core declares is an option the frontend writes into
		// its .opt file, so with nothing to convert to the pair is not
		// declared at all - hiding them would still leave their names behind
		// in there. They are left out where the list is put together below.
		if (s_wua_destinations.empty())
			break;

		// The output directory is whatever the frontend turned out to allow,
		// so its values are built here rather than written in the header.
		size_t index = 0;
		for (const LibretroWuaDestination& destination : s_wua_destinations)
		{
			if (index + 1 >= RETRO_NUM_CORE_OPTION_VALUES_MAX)
				break;
			def.values[index].value = keep(destination.path);
			def.values[index].label = keep(fmt::format("{} ({})", destination.label, destination.path));
			++index;
		}
		def.values[index] = {nullptr, nullptr};
		def.default_value = def.values[0].value;
		break;
	}

	// The fixed options (System to Logging), then the loaded title's graphic
	// packs, then its cheats, then the add-on options, which have no category.
	// RetroArch lists the categories in the order their first option comes
	// in, not in the order of the category table, and an option without a
	// category where it comes, so this order is the menu's (NNshi).
	static std::vector<struct retro_core_option_v2_definition> all;
	all.clear();
	std::vector<struct retro_core_option_v2_definition> addons;
	for (const struct retro_core_option_v2_definition& def : option_defs_us)
	{
		if (!def.key)
			break;
		if (!accountsKnown && (!strcmp(def.key, "cemu_account") || !strcmp(def.key, "cemu_create_account") || !strcmp(def.key, "cemu_rename_account") || !strcmp(def.key, "cemu_remove_account")))
			continue;
		if (s_wua_destinations.empty() && (!strcmp(def.key, "cemu_wua_output_dir") || !strcmp(def.key, "cemu_convert_to_wua")))
			continue;
		if (!def.category_key)
			addons.push_back(def);
		else
			all.push_back(def);
	}
	for (const bool cheats : {false, true})
	{
		for (size_t i = 0; i < s_pack_option_defs.size(); i++)
		{
			const bool cheat = s_pack_option_defs[i].category_key && !strcmp(s_pack_option_defs[i].category_key, "cheats");
			if (cheat == cheats && (withReplacements || s_pack_options[i].originalKey.empty()))
				all.push_back(s_pack_option_defs[i]);
		}
	}
	all.insert(all.end(), addons.begin(), addons.end());
	all.push_back({});
	options_us.definitions = all.data();

	bool categories_supported = false;
	libretro_set_core_options(cb, &categories_supported);

	// Declaring the options again shows every one of them, and the frontend
	// asks libretro_update_options_display only after a value changes: an
	// option hidden before (the layout slots above the count) stayed in the menu until the next change
	// (NNshi). Hidden again here, as soon as they are declared.
	libretro_update_screen_layout_visibility();
	libretro_update_convert_visibility();
	libretro_update_pack_visibility();
	libretro_update_addon_visibility();
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
// Audio goes out in batches only (LibretroAudioAPI::FlushAudio), so the
// single-sample callback is not kept.
RETRO_API void retro_set_audio_sample(retro_audio_sample_t) {}
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

RETRO_API void retro_init()
{
	if (s_initialized)
		return;
	// The frame gate's and the frame handoff's eventcounts, before any thread
	// that could wait on them. Without them nothing can wait, so nothing runs.
	if (!libretro_wake_init())
	{
		libretro_log(RETRO_LOG_ERROR, "could not set up the frame gate's eventcounts\n");
		return;
	}

	// what the core's threads keep for themselves, freed as each ends
	thread_end_init();

	// Breadcrumbs through the frontend's log rather than Cemu's. Cemu's log.txt
	// does not exist until the paths below are set up, so a core that dies in
	// here leaves nothing behind at all - which is exactly what jacklavin saw
	// when it started crashing at core selection, before any content.
	libretro_log(RETRO_LOG_INFO, "retro_init: start (%s)\n", BUILD_VERSION_WITH_NAME_STRING);

	// the network transfer thread, before anything transfers
	http_xfer_init();
	// and the threads a title's curl transfers run on
	nlibcurl::StartWorkers();

	LibretroAudioAPI::SetAudioCallback([](const int16_t* data, size_t frames) -> size_t {
		if (s_audio_submission_allowed && audio_batch_cb && data && frames > 0)
			return audio_batch_cb(data, frames);
		return 0;
	});

	libretro_log(RETRO_LOG_INFO, "retro_init: resolving paths\n");
	libretro_init_paths();

	// settings.xml is not read: the core starts from Cemu's defaults, and what
	// the user sets comes from the core options (the .opt file) alone. Reading
	// it let a standalone install's settings.xml, or one left over from an
	// older build of the core, decide things no option showed and contradict
	// the ones that did. Nothing saves it either.
	GetConfig().SetMLCPath(s_mlc_path);
	cemuLog_log(LogType::Force, "mlc01: {}", _pathToUtf8(ActiveSettings::GetMlcPath()));
	libretro_create_default_mlc_files(ActiveSettings::GetMlcPath());

	// Where updates and DLC go. Neither is content the frontend can hand over:
	// an update mounts over the base title's /vol/content and a DLC mounts as
	// /vol/aoc, and both are chosen by title id out of the title list rather
	// than by the path that was loaded. So the only thing a core without a file
	// browser is missing is a place to put them, and this is it - scanned like
	// any of Cemu's own game paths, which means it takes an update in the raw
	// NUS form it is downloaded in (.app and .h3 files next to title.tmd and
	// title.tik) as well as an unpacked code/content/meta folder, and it
	// descends into subdirectories, so one folder per update or DLC is fine.
	//
	// Nothing is copied anywhere: the files stay where the user put them, which
	// for a title update is several gigabytes not written twice.
	{
		const fs::path extraTitles = ActiveSettings::GetUserDataPath("titles");
		FileStream::CreateDirectories(extraTitles);
		const std::string extraTitlesUtf8 = _pathToUtf8(extraTitles);
		auto& gamePaths = GetConfig().game_paths;
		if (std::find(gamePaths.begin(), gamePaths.end(), extraTitlesUtf8) == gamePaths.end())
			gamePaths.emplace_back(extraTitlesUtf8);
		cemuLog_log(LogType::Force, "updates and DLC: {}", extraTitlesUtf8);
	}

	libretro_log(RETRO_LOG_INFO, "retro_init: choosing the graphics API\n");

	// Select graphics API based on core option
#ifdef ENABLE_OPENGL
	s_graphics_api = SelectedGraphicsAPI::OpenGL;
#else
	// Android and macOS build without the OpenGL backend (see ENABLE_OPENGL in
	// CMakeLists.txt), so Vulkan is the only renderer this core has. Defaulting
	// to OpenGL there left retro_load_game setting up no renderer at all while
	// still reporting success: the game never booted, nothing was ever logged,
	// and the frontend was left presenting a core that never hands it a frame.
	s_graphics_api = SelectedGraphicsAPI::Vulkan;
#endif
#ifdef ENABLE_VULKAN
	bool useVulkan = (s_graphics_api == SelectedGraphicsAPI::Vulkan);
#ifdef ENABLE_OPENGL
	if (const char* v = libretro_get_option_value("cemu_gpu_api"))
		useVulkan = libretro_iequals(v, "vulkan");
#endif
	if (useVulkan)
	{
		if (InitializeGlobalVulkan() && g_vulkan_available)
		{
			s_graphics_api = SelectedGraphicsAPI::Vulkan;
			GetConfig().graphic_api = kVulkan;
			libretro_log(RETRO_LOG_INFO, "Vulkan graphics API selected\n");
		}
		else
		{
			s_graphics_api = SelectedGraphicsAPI::OpenGL;
			libretro_log(RETRO_LOG_WARN, "Vulkan not available, falling back to OpenGL\n");
		}
	}
#endif
	if (s_graphics_api == SelectedGraphicsAPI::OpenGL)
		GetConfig().graphic_api = kOpenGL;

	libretro_log(RETRO_LOG_INFO, "retro_init: activating settings\n");
	ActiveSettings::Init();

	// Set system implementation
	CafeSystem::SetImplementation(&s_systemImpl);

	// the GamePad's rumble patterns, before any game can push one
	if (!s_vpad_rumble)
		s_vpad_rumble = rumble_queue_new();

	s_initialized = true;
	libretro_log(RETRO_LOG_INFO, "retro_init: done\n");
}

// retro_deinit is defined after retro_unload_game

RETRO_API unsigned retro_api_version()
{
	return RETRO_API_VERSION;
}

RETRO_API void retro_get_system_info(struct retro_system_info* info)
{
	info->library_name = "ParaLLEl GX2";
	info->library_version = "2.6-372-g29f2f1fa";
	info->need_fullpath = true;
	// tmd: NUS/WUP dumps are a directory of .app files next to a title.tmd,
	// and pointing the core at that title.tmd loads the title.
	info->valid_extensions = "wud|wux|wua|iso|rpx|elf|tmd";
	info->block_extract = false;
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info* info)
{
	// The frontend asks for this right after retro_load_game, before the core
	// options are applied in the first retro_run - so read the output size
	// the option asks for here, as the geometry has to say it from the start.
	if (!s_out_size_taken)
		if (const char* v = libretro_get_option_value("cemu_internal_resolution"))
		{
			unsigned w, h;
			if (libretro_parse_internal_resolution(v, w, h))
			{
				s_wanted_out_width = w;
				s_wanted_out_height = h;
				libretro_publish_tv_start_size();
			}
		}
	// Room for Both Screens at the Internal Resolution asked for: the GamePad's
	// 854x480 under the TV, so 3x is 3840x2640, past four times 720p's height
	// (libretro_screen_size)
	{
		const uint32_t tvHeight = s_out_size_taken ? s_out_height : s_wanted_out_height;
		s_max_out_height = std::max<uint32_t>(s_max_out_height, tvHeight + 480);
	}
	info->geometry.base_width = s_reported_out_width = libretro_out_width();
	info->geometry.base_height = s_reported_out_height = libretro_out_height();
	info->geometry.max_width = std::max(s_max_out_width, info->geometry.base_width);
	info->geometry.max_height = std::max(s_max_out_height, info->geometry.base_height);
	info->geometry.aspect_ratio = s_reported_out_aspect = libretro_out_aspect(info->geometry.base_width, info->geometry.base_height);
	if (!s_game_loaded)
		s_output_fps = libretro_wanted_fps();
	info->timing.fps = s_output_fps;
	info->timing.sample_rate = 48000.0;
}

// A graphic pack with a frame rate of its own turned out to be active once the
// title started (packs are activated then), or stopped being: tell the
// frontend.
//
// steady: the title may change its swap interval while it runs - a 60 fps menu
// in front of a 30 fps game, a loading screen - and a new rate reinitialises
// RetroArch's audio, so from retro_run a rate is taken once it has held for
// a second. Option changes and the start of a title take it at once.
static void libretro_update_output_fps(bool steady = false)
{
	static double s_pending_fps = 0.0;
	static std::chrono::steady_clock::time_point s_pending_since{};
	const double wanted = libretro_wanted_fps();
	if (wanted == s_output_fps)
	{
		s_pending_fps = 0.0;
		return;
	}
	if (steady)
	{
		const auto now = std::chrono::steady_clock::now();
		if (wanted != s_pending_fps)
		{
			s_pending_fps = wanted;
			s_pending_since = now;
			return;
		}
		if (now - s_pending_since < std::chrono::seconds(1))
			return;
	}
	s_pending_fps = 0.0;
	s_output_fps = wanted;
	retro_system_av_info av{};
	retro_get_system_av_info(&av);
	environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &av);
	libretro_log(RETRO_LOG_INFO, "frame rate: %g\n", s_output_fps);
}

// Port 0 is the GamePad (VPAD), or a Wii U Pro Controller in its place; ports
// 1-3 are WPAD channels - a Wii Remote, a Wii U Pro Controller or a Classic
// Controller.
RETRO_API void retro_set_controller_port_device(unsigned port, unsigned device)
{
	if (port >= kLibretroMaxPorts)
		return;

	// Port 0 is the GamePad, alone or with a Wii Remote reading the same pad,
	// or the Pro Controller instead of it - what standalone does when player 1
	// is set to a Pro Controller. Anything else there is the GamePad.
	if (port == 0 && device != RETRO_DEVICE_GAMEPAD_WIIMOTE &&
		device != RETRO_DEVICE_GAMEPAD_WIIMOTE_SIDEWAYS && device != RETRO_DEVICE_PRO)
		device = RETRO_DEVICE_JOYPAD;

	if (s_port_device[port] == device)
		return;
	s_port_device[port] = device;
	if (port == 0)
		LibretroAudioAPI::SetGamePadPresent(libretro_gamepad_on_port1());

	// Before a title is loaded this is just recorded: libretro_setup_controllers
	// runs as part of the launch and will read it then. Changing a port while a
	// title runs takes effect on the spot - InputManager hands padscore a
	// shared_ptr, so swapping one out from under it is safe - but a title that
	// has already asked what is connected will not be told again until it asks,
	// and some only ask once.
	if (s_game_loaded)
		libretro_setup_controllers();
}

// Wake whatever is waiting for a frame that is never coming, and let the frame
// gate go. Both halves of a stop need this - a title that is being shut down
// and a GPU thread that exists without one - and it used to be written out at
// each of the three places that stop something.
static void libretro_wake_frame_waiters()
{
	s_shutting_down = true;
	s_frame_ready.store(true, std::memory_order_release);
	retro_eventcount_notify(&s_frame_wake);
	// Before ShutdownTitle, which stops the GPU thread: a thread parked at the
	// frame gate is a thread that never gets there.
	libretro_frame_gate_release();
}

// Bring a running title down cleanly. Every stop ends here: the close, a
// reset, and the graphics context going away - which is why the name no longer
// says "for exit".
//
// Cemu's emulated filesystem writes through buffered file streams, so
// anything still sitting in those buffers never reaches disk if the process goes
// away underneath them: a game that autosaved just before the frontend closed
// the content comes back with a truncated, unloadable save.
// CafeSystem::ShutdownTitle() ends the scheduler, stops the GPU thread and
// unmounts the save/mlc devices, which closes - and therefore flushes - every
// file the title still had open. It does not touch the renderer, so the shared
// Vulkan device is left alone.
//
// Unbounded, and on the calling thread: every wait inside it is a join, which
// is how the emulator itself ends a title.
//
// Returns true. A title that stopped is one whose GPU thread is
// stopped too, which is what makes tearing the renderer down safe (see
// retro_unload_game). One that did not stop still has threads drawing through
// the frontend's Vulkan device; the teardown happens regardless, and the return
// value is what tells the log which of the two it was.
static bool libretro_stop_title()
{
	if (!s_game_loaded)
	{
		// Reported as stopped, and nothing is stopped: the scheduler, the GPU
		// thread and the title's memory are all left as they are. True whenever
		// the title is genuinely down, and the thing to suspect when a thread
		// turns up alive after a close.
		libretro_log(RETRO_LOG_INFO, "no title was loaded, nothing to shut down\n");
		// Except the recompiler, which starts while the title is still being
		// prepared and so can be running even when no title ever finished
		// loading. CafeSystem::ShutdownTitle is what normally joins it, and
		// that is exactly what is being skipped here - leaving its thread
		// alive inside a static object whose destructor then runs at exit and
		// calls std::terminate on a joinable thread. Closing content a second
		// after opening it does this every time. Shutdown is a no-op if the
		// recompiler never started.
		PPCRecompiler_Shutdown();
		// A GPU thread can exist without a title ever having launched, and it
		// parks at the frame gate like any other.
		libretro_wake_frame_waiters();
		return true;
	}
	s_game_loaded = false;

	// A close and a reset both come through here.
	libretro_stop_rumble();

	libretro_wake_frame_waiters();

	// And the same for the pause gate, which is the other place it waits. A
	// close that arrives after context_destroy finds the GPU thread parked with
	// its renderer already handed back, waiting for the context to come back -
	// which for a close it never does. ShutdownTitle joins that thread, so
	// without this the close would sit in that join for good.
	// Telling it the context is gone for good turns the null renderer it is
	// looking at into the stop signal it already knows how to read, and it
	// leaves through its own exit.
	Latte_AbandonRendererRebuild();
	Latte_ReleaseGpuPause();

	// On this thread, and with no budget on it. Everything it waits for, it
	// waits for by joining: OSSchedulerEnd joins the three scheduler threads,
	// Latte_Stop joins the GPU thread, each IOSU service joins its own. That is
	// how upstream ends a title, and upstream puts no deadline on any of it -
	// so a deadline here would only be this core inventing a failure mode the
	// emulator does not have, and then acting on it by tearing the renderer
	// down under threads that are still running.
	//
	// The line before it is what makes a real hang findable: a log that stops
	// here names the phase it stopped in, and ShutdownTitle traces its own
	// phases underneath.
	cemuLog_log(LogType::Force, "[libretro] shutting the title down: scheduler, GPU thread, IOSU, then the save flush");
	libretro_clear_memory_maps();
	CafeSystem::ShutdownTitle();
	// The backbuffer went with the renderer: nothing left to present
	s_gl_frame_fbo = 0;

	libretro_log(RETRO_LOG_INFO, "title shut down, save data flushed\n");

	return true;
}

RETRO_API void retro_reset()
{
	if (!s_game_loaded || s_game_path.empty())
		return;

	// Asked for here, done in retro_run, and the reason is in sco's reset log:
	// the shutdown and a relaunch were interleaved line for line in the same
	// millisecond, which one thread cannot do. A frontend is free to call
	// retro_reset from a thread of its own - RetroArch's menu task is one - and
	// this core's lifecycle then had two of them in it at once: ShutdownTitle
	// tearing down the state a launch on the other thread was still building,
	// ending in a fault on a fiber whose stack had just been freed.
	//
	// So no lifecycle work happens on whichever thread this is. retro_run is
	// one thread and it already owns every start; it owns this stop too now,
	// and a reset that arrives twice before the next frame is one reset.
	s_reset_requested.store(true, std::memory_order_release);
	libretro_log(RETRO_LOG_INFO, "reset requested\n");
}

// The stop half of a reset, on retro_run's thread. Returns whether the title
// went down; a title that would not stop is not one to start again on top of.
static void libretro_run_removals();

static bool libretro_reset_stop_title()
{
	libretro_log(RETRO_LOG_INFO, "reset - stopping the title\n");

	if (!libretro_stop_title())
	{
		// The GPU thread would not park, which is the case the old exit existed
		// for. Restarting on top of it is the fault this must not commit, so the
		// title stays stopped and the frontend is told, rather than the process
		// disappearing from under it.
		libretro_show_message(RETRO_LOG_ERROR, 6000,
			"Reset failed: the title did not stop cleanly, so it was not restarted");
		return false;
	}

	// What the title had in use when it was to be removed or uninstalled can
	// go now, as at a close - otherwise the restart below would mount the very
	// update or DLC that was just uninstalled.
	libretro_run_removals();
	// The uninstall it asked for is done with that, so its switch goes off as
	// at a close. Not Install Content's: an install runs on beside the title
	// and turns its own switch off when it is done.
	libretro_reset_uninstall_switch();

#ifdef ENABLE_VULKAN
	// Every pool has to be down before a new device is built. They normally go
	// down with the renderer, in the GPU thread's teardown, but that does not
	// run when the thread takes the "graphics context already gone" way out -
	// and then a shader still being compiled against the old device faults the
	// moment the new one appears: RendererShaderVk::CompileInternal on
	// vkShaderComp, 0.1 seconds before "renderer created", which is exactly
	// what a reset of Deus Ex produced here.
	if (s_graphics_api == SelectedGraphicsAPI::Vulkan)
	{
		RendererShaderVk::Shutdown();
		VulkanPipelineStableCache::GetInstance().Close();
		PipelineCompiler::CompileThreadPool_Stop();
	}
#endif

	// The stop is over, and what follows is a start. The shutdown above sets the
	// shutting-down flag for the benefit of everything that has to wind up, and
	// leaving it set through the relaunch is a reset that shuts the title down
	// and then skips every frame of the run that follows.
	s_shutting_down = false;
	return true;
}

// The emulated controllers on ports 2-4, and the Wii Remote port 1 can share
// with the GamePad. The GamePad reads libretro input directly (see vpad.cpp),
// but everything WPAD has to go through Cemu's InputManager: padscore only
// tells a title that a controller is connected when it finds a WPADController
// on that channel (TickFunction in padscore.cpp), and a title that is never
// told will not read one either.

// One mapping: which button of the emulated controller, and which libretro
// input drives it. The three pads below are nothing but lists of these, so they
// are written as lists rather than as three runs of near-identical calls.
struct LibretroPadMapping
{
	uint64 button;
	uint64 source;
};

static void libretro_apply_pad_mappings(const EmulatedControllerPtr& controller,
	const std::shared_ptr<LibretroController>& pad,
	std::initializer_list<LibretroPadMapping> mappings)
{
	for (const LibretroPadMapping& mapping : mappings)
		controller->set_mapping(mapping.button, pad, mapping.source);
}

// A RetroPad as a Wii Remote, held either way up.
//
// Upright: B and A keep the meaning they already have on the GamePad (B
// confirms), 1 and 2 take the two remaining face buttons.
//
// Sideways: the remote is turned a quarter turn anticlockwise - the end with
// the IR window points left, the d-pad sits under the left thumb and 1 and 2
// under the right, which is the grip New Super Mario Bros. Wii and every other
// "hold it like a classic pad" title asks for. Two things follow from that, and
// both of them are mapping rather than emulation: a title is never told which
// way the remote is being held, and the remote reports the same bits either way.
//
//   The d-pad turns with it. A player pushing towards the 1 and 2 buttons means
//   "right", and that direction is the remote's own Down. Hence Up->Right,
//   Right->Down, Down->Left, Left->Up: the quarter turn, spelled out.
//
//   1 and 2 become the face buttons. They are what the right thumb rests on in
//   this grip and what those titles use for jump and run, so they take the two
//   positions a RetroPad's thumb finds first - 2 south, 1 east, keeping the
//   lower of the pair in the lower position. A and B are still reachable, on
//   the two remaining faces.
static void libretro_map_wiimote(const EmulatedControllerPtr& remote,
	const std::shared_ptr<LibretroController>& pad, bool sideways)
{
	using W = WiimoteController;

	if (sideways)
	{
		libretro_apply_pad_mappings(remote, pad, {
			{W::kButtonId_2, kButton0 + RETRO_DEVICE_ID_JOYPAD_B},
			{W::kButtonId_1, kButton0 + RETRO_DEVICE_ID_JOYPAD_A},
			{W::kButtonId_A, kButton0 + RETRO_DEVICE_ID_JOYPAD_Y},
			{W::kButtonId_B, kButton0 + RETRO_DEVICE_ID_JOYPAD_X},
			// The quarter turn, spelled out above.
			{W::kButtonId_Right, kButton0 + RETRO_DEVICE_ID_JOYPAD_UP},
			{W::kButtonId_Left, kButton0 + RETRO_DEVICE_ID_JOYPAD_DOWN},
			{W::kButtonId_Up, kButton0 + RETRO_DEVICE_ID_JOYPAD_LEFT},
			{W::kButtonId_Down, kButton0 + RETRO_DEVICE_ID_JOYPAD_RIGHT},
		});
	}
	else
	{
		libretro_apply_pad_mappings(remote, pad, {
			{W::kButtonId_A, kButton0 + RETRO_DEVICE_ID_JOYPAD_B},
			{W::kButtonId_B, kButton0 + RETRO_DEVICE_ID_JOYPAD_A},
			{W::kButtonId_1, kButton0 + RETRO_DEVICE_ID_JOYPAD_Y},
			{W::kButtonId_2, kButton0 + RETRO_DEVICE_ID_JOYPAD_X},
			{W::kButtonId_Up, kButton0 + RETRO_DEVICE_ID_JOYPAD_UP},
			{W::kButtonId_Down, kButton0 + RETRO_DEVICE_ID_JOYPAD_DOWN},
			{W::kButtonId_Left, kButton0 + RETRO_DEVICE_ID_JOYPAD_LEFT},
			{W::kButtonId_Right, kButton0 + RETRO_DEVICE_ID_JOYPAD_RIGHT},
		});
	}

	// Home on L, not on a stick click: pressing Home is how a game is asked to
	// bring up its controller screen, and L is bound out of the box in
	// RetroArch's default keyboard and pad layouts where L3 is not. A remote has
	// no shoulder button for L to collide with; the two pads below do.
	libretro_apply_pad_mappings(remote, pad, {
		{W::kButtonId_Plus, kButton0 + RETRO_DEVICE_ID_JOYPAD_START},
		{W::kButtonId_Minus, kButton0 + RETRO_DEVICE_ID_JOYPAD_SELECT},
		{W::kButtonId_Home, kButton0 + RETRO_DEVICE_ID_JOYPAD_L},
	});
}

// A Nunchuk on that remote, laid over the upright mapping above. C and Z take
// the two face buttons 1 and 2 had, X and Y - where RetroXR's Dolphin fork
// puts them, so one frontend binding serves both cores - and 1 and 2 move to
// L2 and R2, which a remote held upright leaves free. The Nunchuk's stick is
// the left stick.
static void libretro_map_nunchuk(const EmulatedControllerPtr& remote,
	const std::shared_ptr<LibretroController>& pad)
{
	using W = WiimoteController;

	libretro_apply_pad_mappings(remote, pad, {
		{W::kButtonId_Nunchuck_C, kButton0 + RETRO_DEVICE_ID_JOYPAD_X},
		{W::kButtonId_Nunchuck_Z, kButton0 + RETRO_DEVICE_ID_JOYPAD_Y},
		{W::kButtonId_1, kButton0 + RETRO_DEVICE_ID_JOYPAD_L2},
		{W::kButtonId_2, kButton0 + RETRO_DEVICE_ID_JOYPAD_R2},

		{W::kButtonId_Nunchuck_Up, kAxisYP},
		{W::kButtonId_Nunchuck_Down, kAxisYN},
		{W::kButtonId_Nunchuck_Left, kAxisXN},
		{W::kButtonId_Nunchuck_Right, kAxisXP},
	});
}

// A RetroPad as a Wii U Pro Controller. One for one with the GamePad mapping in
// libretro_poll_input, and for the same reason: the RetroPad is modelled on a
// SNES pad, and the Pro Controller has that same face layout - A east, B south,
// X north, Y west - so matching by name and matching by position agree.
//
// Home has no RetroPad id left: a Pro Controller uses all four shoulders and
// both stick clicks. It is read from RetroXR's id 16 (RETROXR_JOYPAD_ID_HOME),
// and only from a frontend that says it answers that id (JoypadIdCount.h); in
// RetroArch it still goes without.
//
// The sticks come through as axis mappings. libretro_get_joypad_analog has
// already flipped Y, so on the way in positive is up, which is why Up takes the
// P direction here and the SDL mappings in ProController.cpp take the N one.
static void libretro_map_pro(const EmulatedControllerPtr& pro,
	const std::shared_ptr<LibretroController>& pad)
{
	using P = ProController;

	libretro_apply_pad_mappings(pro, pad, {
		{P::kButtonId_A, kButton0 + RETRO_DEVICE_ID_JOYPAD_A}, // east
		{P::kButtonId_B, kButton0 + RETRO_DEVICE_ID_JOYPAD_B}, // south
		{P::kButtonId_X, kButton0 + RETRO_DEVICE_ID_JOYPAD_X}, // north
		{P::kButtonId_Y, kButton0 + RETRO_DEVICE_ID_JOYPAD_Y}, // west

		{P::kButtonId_L, kButton0 + RETRO_DEVICE_ID_JOYPAD_L},
		{P::kButtonId_R, kButton0 + RETRO_DEVICE_ID_JOYPAD_R},
		// HOME on RetroXR's id 16, never read unless the frontend answers it (above).
		{P::kButtonId_Home, kButton0 + RETROXR_JOYPAD_ID_HOME},
		{P::kButtonId_ZL, kButton0 + RETRO_DEVICE_ID_JOYPAD_L2},
		{P::kButtonId_ZR, kButton0 + RETRO_DEVICE_ID_JOYPAD_R2},

		{P::kButtonId_Plus, kButton0 + RETRO_DEVICE_ID_JOYPAD_START},
		{P::kButtonId_Minus, kButton0 + RETRO_DEVICE_ID_JOYPAD_SELECT},

		{P::kButtonId_Up, kButton0 + RETRO_DEVICE_ID_JOYPAD_UP},
		{P::kButtonId_Down, kButton0 + RETRO_DEVICE_ID_JOYPAD_DOWN},
		{P::kButtonId_Left, kButton0 + RETRO_DEVICE_ID_JOYPAD_LEFT},
		{P::kButtonId_Right, kButton0 + RETRO_DEVICE_ID_JOYPAD_RIGHT},

		{P::kButtonId_StickL, kButton0 + RETRO_DEVICE_ID_JOYPAD_L3},
		{P::kButtonId_StickR, kButton0 + RETRO_DEVICE_ID_JOYPAD_R3},

		{P::kButtonId_StickL_Up, kAxisYP},
		{P::kButtonId_StickL_Down, kAxisYN},
		{P::kButtonId_StickL_Left, kAxisXN},
		{P::kButtonId_StickL_Right, kAxisXP},

		{P::kButtonId_StickR_Up, kRotationYP},
		{P::kButtonId_StickR_Down, kRotationYN},
		{P::kButtonId_StickR_Left, kRotationXN},
		{P::kButtonId_StickR_Right, kRotationXP},
	});
}

// A RetroPad as a Classic Controller. The same pad as the Pro one above, minus
// the two stick clicks, which the Classic Controller does not have - so L3 and
// R3 drive nothing here and Home takes L3, which is the one button the Pro
// mapping could not spare.
static void libretro_map_classic(const EmulatedControllerPtr& classic,
	const std::shared_ptr<LibretroController>& pad)
{
	using C = ClassicController;

	libretro_apply_pad_mappings(classic, pad, {
		{C::kButtonId_A, kButton0 + RETRO_DEVICE_ID_JOYPAD_A},
		{C::kButtonId_B, kButton0 + RETRO_DEVICE_ID_JOYPAD_B},
		{C::kButtonId_X, kButton0 + RETRO_DEVICE_ID_JOYPAD_X},
		{C::kButtonId_Y, kButton0 + RETRO_DEVICE_ID_JOYPAD_Y},

		{C::kButtonId_L, kButton0 + RETRO_DEVICE_ID_JOYPAD_L},
		{C::kButtonId_R, kButton0 + RETRO_DEVICE_ID_JOYPAD_R},
		{C::kButtonId_ZL, kButton0 + RETRO_DEVICE_ID_JOYPAD_L2},
		{C::kButtonId_ZR, kButton0 + RETRO_DEVICE_ID_JOYPAD_R2},

		{C::kButtonId_Plus, kButton0 + RETRO_DEVICE_ID_JOYPAD_START},
		{C::kButtonId_Minus, kButton0 + RETRO_DEVICE_ID_JOYPAD_SELECT},
		{C::kButtonId_Home, kButton0 + RETRO_DEVICE_ID_JOYPAD_L3},

		{C::kButtonId_Up, kButton0 + RETRO_DEVICE_ID_JOYPAD_UP},
		{C::kButtonId_Down, kButton0 + RETRO_DEVICE_ID_JOYPAD_DOWN},
		{C::kButtonId_Left, kButton0 + RETRO_DEVICE_ID_JOYPAD_LEFT},
		{C::kButtonId_Right, kButton0 + RETRO_DEVICE_ID_JOYPAD_RIGHT},

		{C::kButtonId_StickL_Up, kAxisYP},
		{C::kButtonId_StickL_Down, kAxisYN},
		{C::kButtonId_StickL_Left, kAxisXN},
		{C::kButtonId_StickL_Right, kAxisXP},

		{C::kButtonId_StickR_Up, kRotationYP},
		{C::kButtonId_StickR_Down, kRotationYN},
		{C::kButtonId_StickR_Left, kRotationXN},
		{C::kButtonId_StickR_Right, kRotationXP},
	});
}

// What a port's device id asks for, once the GamePad has been accounted for.
//
// Anything not named here drives nothing, and that deliberately includes a
// plain RETRO_DEVICE_JOYPAD on ports 2-4: a frontend sets every port to it
// before the user has chosen anything, and the core has always started with no
// WPAD controllers at all. Treating the default as "a pad is plugged in" would
// connect three of them to every title that ever asks.
struct LibretroRemoteExtension
{
	bool nunchuk = false;
	bool motion_plus = false;
};

static EmulatedController::Type libretro_wpad_type(unsigned device, bool* found, bool* sideways,
	LibretroRemoteExtension* extension)
{
	*found = true;
	*sideways = false;
	*extension = {};
	switch (device)
	{
	case RETRO_DEVICE_WIIMOTE: return EmulatedController::Type::Wiimote;
	case RETRO_DEVICE_WIIMOTE_SIDEWAYS:
		*sideways = true;
		return EmulatedController::Type::Wiimote;
	case RETRO_DEVICE_WIIMOTE_NUNCHUK:
		extension->nunchuk = true;
		return EmulatedController::Type::Wiimote;
	case RETRO_DEVICE_WIIMOTE_MOTIONPLUS:
		extension->motion_plus = true;
		return EmulatedController::Type::Wiimote;
	case RETRO_DEVICE_WIIMOTE_MOTIONPLUS_SIDEWAYS:
		*sideways = true;
		extension->motion_plus = true;
		return EmulatedController::Type::Wiimote;
	case RETRO_DEVICE_WIIMOTE_MOTIONPLUS_NUNCHUK:
		extension->nunchuk = true;
		extension->motion_plus = true;
		return EmulatedController::Type::Wiimote;
	case RETRO_DEVICE_PRO: return EmulatedController::Type::Pro;
	case RETRO_DEVICE_CLASSIC: return EmulatedController::Type::Classic;
	default: break;
	}
	*found = false;
	return EmulatedController::Type::Wiimote;
}

static const char* libretro_wpad_name(EmulatedController::Type type, bool sideways)
{
	switch (type)
	{
	case EmulatedController::Type::Pro: return "Wii U Pro Controller";
	case EmulatedController::Type::Classic: return "Classic Controller";
	default: return sideways ? "Wii Remote (sideways)" : "Wii Remote";
	}
}

// Build the WPAD side of the input from s_port_device. Runs once per title
// launch, and again whenever the frontend changes a port while one is running.
static void libretro_setup_controllers()
{
	// Player index 0 is the GamePad; everything WPAD takes the ones after it,
	// in the order the controllers are created - which is also the order
	// InputManager fills its WPAD channels in, so port order is channel order.
	constexpr size_t kWpadPlayerIndexBase = 1;

	auto& inputManager = InputManager::instance();
	for (size_t player = kWpadPlayerIndexBase; player < kWpadPlayerIndexBase + kLibretroMaxPorts; ++player)
		inputManager.delete_controller(player);

	// Port 1 drives the GamePad and, on this device type, the first Wii Remote
	// as well, so a single pad also gets past screens that ask for a remote
	// ("Press 2").
	const bool sharedRemote = s_port_device[0] == RETRO_DEVICE_GAMEPAD_WIIMOTE ||
							  s_port_device[0] == RETRO_DEVICE_GAMEPAD_WIIMOTE_SIDEWAYS;
	const bool sharedRemoteSideways = s_port_device[0] == RETRO_DEVICE_GAMEPAD_WIIMOTE_SIDEWAYS;

	// Port 1 is always polled - it is the GamePad or the Pro Controller in its
	// place. Above it, only the ports
	// that drive something: each one costs twenty calls into the frontend per
	// frame, and an unbound port spends them on answers nobody reads.
	uint32_t polledPorts = 1;
	size_t channel = 0;

	// What each port's remote has fitted, filled in below; the sensors follow
	// once every port is known.
	for (LibretroRemote& r : s_remotes)
	{
		r.active = r.nunchuk = r.motion_plus = false;
		r.ir = {};
	}

	for (uint32_t port = 0; port < kLibretroMaxPorts; ++port)
	{
		EmulatedController::Type type = EmulatedController::Type::Wiimote;
		bool sideways = false;
		LibretroRemoteExtension extension{};
		if (port == 0)
		{
			if (s_port_device[0] == RETRO_DEVICE_PRO)
				type = EmulatedController::Type::Pro;
			else if (!sharedRemote)
				continue;
			sideways = sharedRemoteSideways;
		}
		else
		{
			bool found = false;
			type = libretro_wpad_type(s_port_device[port], &found, &sideways, &extension);
			if (!found)
				continue;
			polledPorts = port + 1;
		}

		auto pad = std::make_shared<LibretroController>(port);
		auto emulated = inputManager.set_controller(kWpadPlayerIndexBase + channel, type, pad);
		if (!emulated)
			continue;

		switch (type)
		{
		case EmulatedController::Type::Pro: libretro_map_pro(emulated, pad); break;
		case EmulatedController::Type::Classic: libretro_map_classic(emulated, pad); break;
		default: libretro_map_wiimote(emulated, pad, sideways); break;
		}

		// A remote on ports 2-4 reads motion and points (port 1's sensors and
		// pointer are the GamePad's), and says what is in its extension port.
		if (type == EmulatedController::Type::Wiimote && port != 0)
		{
			if (extension.nunchuk)
				libretro_map_nunchuk(emulated, pad);

			if (auto remote = std::dynamic_pointer_cast<WiimoteController>(emulated))
			{
				remote->set_device_type(extension.motion_plus
					? (extension.nunchuk ? kWAPDevMPLSFreeStyle : kWAPDevMPLS)
					: (extension.nunchuk ? kWAPDevFreestyle : kWAPDevCore));
			}

			// Motion is read only from controllers whose settings allow it
			// (ControllerBase::use_motion); whether there is any is theirs to say.
			pad->set_use_motion(true);
			if (extension.nunchuk)
			{
				auto nunchukMotion = std::make_shared<LibretroNunchukMotion>(port);
				nunchukMotion->set_use_motion(true);
				emulated->add_controller(nunchukMotion);
			}

			LibretroRemote& r = s_remotes[port];
			r.active = true;
			r.nunchuk = extension.nunchuk;
			r.motion_plus = extension.motion_plus;
		}

		libretro_log(RETRO_LOG_INFO, "%s%s%s on RetroPad port %u (WPAD channel %u)\n",
			libretro_wpad_name(type, sideways),
			extension.motion_plus ? " + MotionPlus" : "", extension.nunchuk ? " + Nunchuk" : "",
			(unsigned)port + 1, (unsigned)channel + 1);
		++channel;
	}

	s_polled_ports = polledPorts;
	// The sensors follow what is plugged in: a remote's turn on, a Pro
	// Controller's - or an empty port's - go off.
	libretro_update_remote_sensors();
	if (channel == 0 && log_cb)
		libretro_log(RETRO_LOG_INFO, "no Wii Remote or Pro/Classic Controller on any port\n");
}

static void libretro_set_convert_status(std::string text, int progress)
{
	s_convert_status.Write([&] { return LibretroConvertStatus{std::move(text), progress}; });
}

// Everything the title is made of - base, update, DLC - written into the folder
// the user picked. What a user wants out of this is one portable file, and a
// .wua without the update is not that.
static void libretro_start_wua_conversion(TitleId baseTitleId, const fs::path& gamePath)
{
	s_convert_game_info = std::make_unique<GameInfo2>(CafeTitleList::GetGameInfo(baseTitleId));
	if (!s_convert_game_info->IsValid())
	{
		libretro_set_convert_status("Conversion failed: the title could not be opened");
		s_convert_finished = true;
		return;
	}

	static std::vector<TitleInfo*> titles;
	titles.clear();
	titles.push_back(&s_convert_game_info->GetBase());
	if (s_convert_game_info->HasUpdate())
		titles.push_back(&s_convert_game_info->GetUpdate());
	for (TitleInfo& aoc : s_convert_game_info->GetAOC())
		titles.push_back(&aoc);

	// Where it goes: the destination the user picked, as long as it is still
	// one of the ones offered. A value left in the .opt from another title, or
	// a folder that has since gone, falls back to the first offer.
	std::string outputDir;
	if (const char* chosen = libretro_get_option_value("cemu_wua_output_dir"))
	{
		for (const LibretroWuaDestination& destination : s_wua_destinations)
		{
			if (destination.path == chosen)
			{
				outputDir = destination.path;
				break;
			}
		}
	}
	if (outputDir.empty() && !s_wua_destinations.empty())
		outputDir = s_wua_destinations.front().path;
	if (outputDir.empty())
	{
		libretro_set_convert_status(fmt::format("Not converting: {}",
			s_wua_unavailable_reason.empty() ? std::string("no destination is available") : s_wua_unavailable_reason));
		s_convert_finished = true;
		return;
	}

	// Never over a file that is there (sco8487): the content itself may be a
	// .wua of that name, the title may still be running from it, and adding an
	// update changes what the name says only sometimes. A taken name gets a
	// number after it instead.
	const std::string outputName = libretro_wua_output_name(gamePath, *s_convert_game_info);
	fs::path outputPath = _utf8ToPath(libretro_path_join(outputDir, outputName));
	{
		const std::string stem = outputName.substr(0, outputName.size() - 4); // without ".wua"
		for (int n = 2; FileStream::Exists(outputPath) || FileStream::Exists(fs::path(outputPath).concat(".tmp")); n++)
			outputPath = _utf8ToPath(libretro_path_join(outputDir, fmt::format("{} ({}).wua", stem, n)));
	}

	// The preconditions are checked again here rather than trusted from the
	// menu: that was built when the content loaded, and the folder is somebody
	// else's to change in the meantime.
	if (!FileStream::IsDirectory(_utf8ToPath(outputDir)))
	{
		libretro_set_convert_status(fmt::format("Not converting: {} is not there any more", outputDir));
		s_convert_finished = true;
		return;
	}
	// Room for it, where that can be asked. A saf:// destination cannot be
	// asked - nothing in the VFS reports free space - so there the write is
	// what finds out, but a local folder can say no before the user spends
	// minutes on it.
	if (outputDir.find("://") == std::string::npos)
	{
		const uintmax_t needed = libretro_title_input_size(titles);
		std::error_code ec;
		const fs::space_info space = fs::space(_utf8ToPath(outputDir), ec);
		if (!ec && needed > 0 && space.available < needed)
		{
			libretro_set_convert_status(fmt::format("Not converting: {} MiB free in {}, {} MiB needed",
				space.available / 1024 / 1024, outputDir, needed / 1024 / 1024));
			s_convert_finished = true;
			return;
		}
	}

	libretro_set_convert_status("Counting files...");
	cemuLog_log(LogType::Force, "Converting {} to {}", _pathToUtf8(gamePath), _pathToUtf8(outputPath));

	s_convert_thread = std::thread([outputPath]() {
		SetThreadName("wuaConvert");
		std::string error;
		const bool ok = TitleConverter::ConvertToWUA(titles, outputPath, s_convert_cancel,
			[](const TitleConverter::Progress& p) {
				if (p.filesDone == 0)
				{
					libretro_set_convert_status(fmt::format("Counting files... ({})", p.filesTotal));
					return;
				}
				const uint64 total = p.bytesTotal ? p.bytesTotal : 1;
				const int percent = (int)(p.bytesDone * 100 / total);
				libretro_set_convert_status(fmt::format("Converting: {}/{} MiB, file {}/{}",
					p.bytesDone / 1024 / 1024, p.bytesTotal / 1024 / 1024,
					p.filesDone, p.filesTotal), percent);
			},
			error);

		libretro_set_convert_status(ok ? fmt::format("Done: {}", _pathToUtf8(outputPath.filename()))
									   : fmt::format("Conversion failed: {}", error));
		cemuLog_log(LogType::Force, "Conversion {}", ok ? "finished" : fmt::format("failed: {}", error));
		s_convert_finished = true;
	});
}

// Installing what is in system/Cemu/titles into mlc01, the way the wx front
// end's "Install game update or DLC" does (issue #23). Scanning that folder
// already made updates and DLC work where they lie; this is for the user who
// wants them in the emulated console's storage, as upstream keeps them. It
// runs beside the title, on the conversion's thread and with its progress bar.
// Files the running title had in use when they were to be removed or
// uninstalled: deleted once the title has stopped, at a close in
// retro_unload_game and at a reset before the title starts again.
// Queued by the install's thread with no lock, taken by the frontend's.
static MpscList<fs::path> s_remove_on_unload;

static void libretro_remove_on_unload(const fs::path& path)
{
	s_remove_on_unload.Push(path);
}

static void libretro_run_removals()
{
	std::vector<fs::path> paths;
	s_remove_on_unload.TakeAll([&](fs::path&& path) {
		if (std::find(paths.begin(), paths.end(), path) == paths.end())
			paths.push_back(std::move(path));
	});
	for (const fs::path& path : paths)
	{
		const bool removed = FileStream::RemoveAll(path);
		cemuLog_log(LogType::Force, "install: removed {} now that the title is closed{}", _pathToUtf8(path), removed ? "" : " (not all of it could be)");
	}
}

// Updates and DLC loaded as content: the title.tmd of one, opened through the
// frontend, is installed rather than booted - the core's counterpart of
// standalone's File > Install game update or DLC, from wherever the files are.
static bool s_install_content = false;

static void libretro_start_install(std::vector<TitleInfo> found, bool removeSource, bool fromContent);
static void libretro_install_titles(std::vector<TitleInfo> found, bool removeSource, bool fromContent, bool haveRunning, TitleId runningBase);
static bool libretro_running_base_title(TitleId& runningBase);

// A fresh scan of the game paths, waited for. WaitForMandatoryScan returns at
// once whenever the title list was read from its cache file, so a game put
// into the titles folder since the last scan was simply not in the list, and
// Install Games found nothing to install (Shoegzer).
static void libretro_rescan_titles()
{
	CafeTitleList::Refresh();
	CafeTitleList::WaitForScan();
}

// Account names from a text file, as a core option cannot hold free text
// (NNshi): system/Cemu/account_name.txt has a line per account,
// "<persistent id> = <name>", and each time a title starts, or an account is
// made or removed, the accounts take their names from it, up to the console's
// ten characters. The core writes
// the file itself, with every account there is, so the ids need not be looked
// up (Shoegzer). A line that is a name alone, the file's earlier form, names
// the account the title starts with.
// With readNames off the file is only written from the accounts as they are:
// after a rename made in the core, its lines are the old names.
static void libretro_apply_account_name_file(bool readNames)
{
	const fs::path path = ActiveSettings::GetUserDataPath("account_name.txt");
	const auto trim = [](std::string_view text) {
		while (!text.empty() && std::isspace((unsigned char)text.back()))
			text.remove_suffix(1);
		while (!text.empty() && std::isspace((unsigned char)text.front()))
			text.remove_prefix(1);
		return text;
	};
	// what the file holds, to write it again only if it changes
	std::string original;
	std::vector<std::pair<uint32, std::string>> wanted;
	std::string nameAlone;
	{
		// the lines where they lie, in the file's mapping
		MappedFile in(path);
		const std::string_view all((const char*)in.data(), in.size());
		original.assign(all);
		for (size_t pos = 0; pos < all.size();)
		{
			size_t nl = all.find('\n', pos);
			if (nl == std::string_view::npos)
				nl = all.size();
			const std::string_view line = trim(all.substr(pos, nl - pos));
			pos = nl + 1;
			if (!readNames || line.empty() || line[0] == '#')
				continue;
			const size_t equals = line.find('=');
			const std::string_view id = equals == std::string_view::npos ? std::string_view() : trim(line.substr(0, equals));
			uint32 persistentId = 0;
			const bool isId = !id.empty() && id.size() <= 8 &&
				std::from_chars(id.data(), id.data() + id.size(), persistentId, 16).ptr == id.data() + id.size();
			if (isId && persistentId != 0)
				wanted.emplace_back(persistentId, std::string(trim(line.substr(equals + 1))));
			else if (nameAlone.empty())
				nameAlone = std::string(line);
		}
		// let go before the file is written below: Windows will not truncate
		// a file that is mapped
	}
	if (!nameAlone.empty())
		wanted.emplace_back(GetConfig().account.m_persistent_id, nameAlone);

	bool renamed = false;
	for (const auto& [persistentId, text] : wanted)
	{
		std::wstring name = boost::nowide::widen(text);
		if (name.empty())
			continue;
		if (name.size() > 10)
			name.resize(10);
		Account account = Account::GetAccount(persistentId);
		if (account.GetPersistentId() != persistentId || account.GetMiiName() == name)
			continue;
		account.SetMiiName(name);
		if (const std::error_code ec = account.Save())
			libretro_log(RETRO_LOG_WARN, "could not save the name of account %08x from account_name.txt: %s\n", persistentId, ec.message().c_str());
		else
		{
			renamed = true;
			libretro_log(RETRO_LOG_INFO, "account %08x named from account_name.txt\n", persistentId);
		}
	}

	std::string listing =
		"# Account names. One line per account: <id> = <name>, the name up to ten characters.\n"
		"# Change a name here and the account has it the next time a game starts.\n"
		"# This file is written again at each start, and when an account is made or removed.\n";
	for (const Account& account : Account::RefreshAccounts())
		listing += fmt::format("{:08x} = {}\n", account.GetPersistentId(), boost::nowide::narrow(std::wstring(account.GetMiiName())));
	if (listing != original && !FileStream::WriteFile(path, listing.data(), listing.size()))
		libretro_log(RETRO_LOG_WARN, "could not write account_name.txt\n");
	// the account lists of the options show names: declared again, or they
	// kept the old one until the core was next loaded (Shoegzer)
	if (renamed)
		libretro_publish_core_options(environ_cb);
}

static void libretro_request_install()
{
	s_convert_finished = false;
	s_convert_cancel = false;
	s_convert_mode.store(true);
	libretro_set_convert_status("Looking for title updates and DLC...");
	libretro_update_convert_visibility();

	const char* removeOption = libretro_get_option_value("cemu_install_remove_source");
	const bool removeSource = removeOption && libretro_iequals(removeOption, "enabled");

	TitleId runningBase = 0;
	const bool haveRunning = libretro_running_base_title(runningBase);
	if (s_convert_thread.joinable())
		s_convert_thread.join();
	s_convert_thread = std::thread([removeSource, haveRunning, runningBase]() {
		SetThreadName("titleInstall");
		// What the scan found in the titles folder: updates and DLC only, the
		// newest version of each.
		const fs::path titlesDir = ActiveSettings::GetUserDataPath("titles");
		libretro_rescan_titles();
		std::vector<TitleInfo> found;
		std::string titlesPrefix = _pathToUtf8(titlesDir.lexically_normal());
		if (!titlesPrefix.empty() && titlesPrefix.back() != (char)fs::path::preferred_separator)
			titlesPrefix += (char)fs::path::preferred_separator;
		{
			auto titleList = CafeTitleList::ReadList();
			for (const auto& title : titleList->titles)
			{
				const std::string p = _pathToUtf8(title->GetPath().lexically_normal());
				if (!title->IsValid() || p.size() <= titlesPrefix.size() || p.compare(0, titlesPrefix.size(), titlesPrefix) != 0)
					continue;
				const auto type = TitleIdParser(title->GetAppTitleId()).GetType();
				if (type != TitleIdParser::TITLE_TYPE::BASE_TITLE_UPDATE && type != TitleIdParser::TITLE_TYPE::AOC)
					continue;
				auto same = std::find_if(found.begin(), found.end(), [&](const TitleInfo& other) {
					return other.GetAppTitleId() == title->GetAppTitleId();
				});
				if (same == found.end())
					found.emplace_back(*title);
				else if (title->GetAppTitleVersion() > same->GetAppTitleVersion())
					*same = *title;
			}
		}
		if (found.empty())
		{
			libretro_set_convert_status(fmt::format("Nothing to install: no title updates or DLC in {}", _pathToUtf8(titlesDir)));
			s_convert_finished = true;
			return;
		}
		libretro_install_titles(std::move(found), removeSource, false, haveRunning, runningBase);
	});
}

// Removes the loaded game's installed update and DLC from mlc01. The title may
// be running from them, so they go once it is closed.
static bool libretro_request_uninstall()
{
	if (!s_game_loaded || s_game_path.empty())
	{
		libretro_show_message(RETRO_LOG_WARN, 4000, "Nothing to uninstall: no game is running");
		return false;
	}
	TitleInfo running{_utf8ToPath(s_game_path)};
	TitleId base = 0;
	if (!running.IsValid() || !CafeTitleList::FindBaseTitleId(running.GetAppTitleId(), base))
	{
		libretro_show_message(RETRO_LOG_WARN, 4000, "Nothing to uninstall: the running title could not be identified");
		return false;
	}
	uint32 found = 0;
	// 0005000E is the update of 00050000-xxxxxxxx, 0005000C its DLC
	for (const uint32 high : {0x0005000Eu, 0x0005000Cu})
	{
		const fs::path path = ActiveSettings::GetMlcPath(fmt::format("usr/title/{:08x}/{:08x}", high, (uint32)base));
		if (!FileStream::Exists(path))
			continue;
		libretro_remove_on_unload(path);
		found++;
	}
	libretro_show_message(RETRO_LOG_INFO, 6000, found
		? "The installed update and DLC of this game will be removed from mlc01 when it is closed"
		: "This game has no update or DLC installed in mlc01");
	return found != 0;
}

// Installs every game in system/Cemu/titles into mlc01, as the console installs
// a game from its disc - never the one running, which a console does not
// install either (Shoegzer). A game is a disc image (.wud, .wux, .iso) or a
// .wua, and from a .wua the update and DLC it holds go in with it. Like
// Install Content it runs on the conversion's thread with its progress shown,
// and a game installed in the same or a newer version is left alone.
static bool libretro_request_install_game()
{
	s_convert_finished = false;
	s_convert_cancel = false;
	s_convert_mode.store(true);
	libretro_set_convert_status("Looking for games...");
	libretro_update_convert_visibility();

	const char* removeOption = libretro_get_option_value("cemu_install_remove_source");
	const bool removeSource = removeOption && libretro_iequals(removeOption, "enabled");

	TitleId runningBase = 0;
	const bool haveRunning = libretro_running_base_title(runningBase);
	if (s_convert_thread.joinable())
		s_convert_thread.join();
	s_convert_thread = std::thread([removeSource, haveRunning, runningBase]() {
		SetThreadName("gameInstall");
		const fs::path titlesDir = ActiveSettings::GetUserDataPath("titles");
		libretro_rescan_titles();
		std::string titlesPrefix = _pathToUtf8(titlesDir.lexically_normal());
		if (!titlesPrefix.empty() && titlesPrefix.back() != (char)fs::path::preferred_separator)
			titlesPrefix += (char)fs::path::preferred_separator;
		std::vector<fs::path> gamePaths;
		{
			auto titleList = CafeTitleList::ReadList();
			for (const auto& title : titleList->titles)
			{
				const std::string p = _pathToUtf8(title->GetPath().lexically_normal());
				if (!title->IsValid() || p.size() <= titlesPrefix.size() || p.compare(0, titlesPrefix.size(), titlesPrefix) != 0)
					continue;
				if (TitleIdParser(title->GetAppTitleId()).GetType() != TitleIdParser::TITLE_TYPE::BASE_TITLE)
					continue;
				if (std::find(gamePaths.begin(), gamePaths.end(), title->GetPath()) == gamePaths.end())
					gamePaths.push_back(title->GetPath());
			}
		}

		// Everything each one holds, the newest version of each title.
		std::vector<TitleInfo> found;
		for (const fs::path& path : gamePaths)
		{
			for (TitleInfo& title : TitleConverter::TitlesInContent(path))
			{
				auto same = std::find_if(found.begin(), found.end(), [&](const TitleInfo& other) {
					return other.GetAppTitleId() == title.GetAppTitleId();
				});
				if (same == found.end())
					found.emplace_back(std::move(title));
				else if (title.GetAppTitleVersion() > same->GetAppTitleVersion())
					*same = std::move(title);
			}
		}
		if (found.empty())
		{
			libretro_set_convert_status(fmt::format("Nothing to install: no games in {}", _pathToUtf8(titlesDir)));
			s_convert_finished = true;
			return;
		}
		libretro_install_titles(std::move(found), removeSource, false, haveRunning, runningBase);
	});
	return true;
}

// Removes the running game's installed copy from mlc01 once it is closed: it
// may be running from it. Update, DLC and saves stay.
static bool libretro_request_uninstall_game()
{
	if (!s_game_loaded || s_game_path.empty())
	{
		libretro_show_message(RETRO_LOG_WARN, 4000, "Nothing to uninstall: no game is running");
		return false;
	}
	TitleInfo running{_utf8ToPath(s_game_path)};
	TitleId base = 0;
	if (!running.IsValid() || !CafeTitleList::FindBaseTitleId(running.GetAppTitleId(), base))
	{
		libretro_show_message(RETRO_LOG_WARN, 4000, "Nothing to uninstall: the running title could not be identified");
		return false;
	}
	// The game and, as Install Games installs them with it from a .wua, its
	// update (0005000e) and DLC (0005000c): the same title, with the high
	// half of the ID telling them apart
	const fs::path path = ActiveSettings::GetMlcPath(fmt::format("usr/title/{:08x}/{:08x}", (uint32)(base >> 32), (uint32)base));
	if (!FileStream::Exists(path))
	{
		libretro_show_message(RETRO_LOG_INFO, 6000, "This game is not installed in mlc01");
		return false;
	}
	libretro_remove_on_unload(path);
	bool withMore = false;
	for (const uint32 high : {0x0005000eu, 0x0005000cu})
	{
		const fs::path more = ActiveSettings::GetMlcPath(fmt::format("usr/title/{:08x}/{:08x}", high, (uint32)base));
		if (FileStream::Exists(more))
		{
			libretro_remove_on_unload(more);
			withMore = true;
		}
	}
	libretro_show_message(RETRO_LOG_INFO, 6000, withMore ?
		"The installed copy of this game, its title update and DLC will be removed from mlc01 when it is closed" :
		"The installed copy of this game will be removed from mlc01 when it is closed");
	return true;
}

static void libretro_install_titles(std::vector<TitleInfo> found, bool removeSource, bool fromContent, bool haveRunning, TitleId runningBase)
{
	SetThreadName("titleInstall");
	const fs::path titlesDir = ActiveSettings::GetUserDataPath("titles");
	std::string titlesPrefix = _pathToUtf8(titlesDir.lexically_normal());
	if (!titlesPrefix.empty() && titlesPrefix.back() != (char)fs::path::preferred_separator)
		titlesPrefix += (char)fs::path::preferred_separator;
	const auto inTitlesDir = [&titlesPrefix](const fs::path& path) {
		const std::string p = _pathToUtf8(path.lexically_normal());
		return p.size() > titlesPrefix.size() && p.compare(0, titlesPrefix.size(), titlesPrefix) == 0;
	};

	uint32 installed = 0, upToDate = 0, failed = 0, kept = 0, deferred = 0;
	std::string lastError;
	// Disc images and .wua files in titles, and which of their titles are now
	// installed: one goes once everything it holds is
	std::map<fs::path, std::set<uint64>> archives;
	const auto isArchive = [](const TitleInfo& t) {
		return t.GetFormat() == TitleInfo::TitleDataFormat::WUD || t.GetFormat() == TitleInfo::TitleDataFormat::WIIU_ARCHIVE;
	};
	for (size_t i = 0; i < found.size() && !s_convert_cancel.load(); i++)
	{
		TitleInfo& title = found[i];
		const auto titleType = TitleIdParser(title.GetAppTitleId()).GetType();
		const bool isUpdate = titleType == TitleIdParser::TITLE_TYPE::BASE_TITLE_UPDATE;
		const bool isBase = titleType == TitleIdParser::TITLE_TYPE::BASE_TITLE;
		std::string name = title.ParseXmlInfo() ? title.GetMetaTitleName() : std::string();
		if (name.empty())
			name = fmt::format("{:016x}", title.GetAppTitleId());
		const std::string label = fmt::format("{} {} v{}", isBase ? "game" : isUpdate ? "title update" : "DLC", name, title.GetAppTitleVersion());
		const fs::path target = ActiveSettings::GetMlcPath(title.GetInstallPath());

		// The same or a newer version already installed is left alone, as
		// the wx installer does unless told to downgrade.
		bool done = false;
		{
			TitleInfo existing{target};
			if (existing.IsValid() && existing.ParseXmlInfo() && existing.GetAppTitleVersion() >= title.GetAppTitleVersion())
			{
				upToDate++;
				done = true;
				cemuLog_log(LogType::Force, "install: {} is already installed", label);
			}
		}
		if (!done)
		{
			cemuLog_log(LogType::Force, "install: {} from {} to {}", label, _pathToUtf8(title.GetPath()), _pathToUtf8(target));
			std::string error;
			const size_t index = i + 1, count = found.size();
			const bool ok = TitleConverter::InstallTitle(&title, target, s_convert_cancel,
				[&label, index, count](const TitleConverter::Progress& p) {
					const uint64 total = p.bytesTotal ? p.bytesTotal : 1;
					libretro_set_convert_status(fmt::format("Installing {}/{}: {} - {}/{} MiB",
						index, count, label, p.bytesDone / 1024 / 1024, p.bytesTotal / 1024 / 1024),
						(int)(p.bytesDone * 100 / total));
				},
				error);
			if (!ok)
			{
				failed++;
				lastError = fmt::format("{}: {}", label, error);
				cemuLog_log(LogType::Force, "install: {} failed: {}", label, error);
				continue;
			}
			installed++;
			done = true;
		}
		if (done && removeSource && isArchive(title) && inTitlesDir(title.GetPath()))
		{
			archives[title.GetPath()].insert(title.GetAppTitleId());
			continue;
		}

		// Only what is in its own folder under titles, and only the forms
		// that are nothing but this title: a .wua or a disc image can hold
		// the base game too.
		if (done && removeSource)
		{
			TitleId base = 0;
			const bool inUse = haveRunning && CafeTitleList::FindBaseTitleId(title.GetAppTitleId(), base) && base == runningBase;
			fs::path source = title.GetPath();
			if (title.GetFormat() == TitleInfo::TitleDataFormat::NUS)
				source = source.parent_path();
			const bool removable = (title.GetFormat() == TitleInfo::TitleDataFormat::NUS ||
				title.GetFormat() == TitleInfo::TitleDataFormat::HOST_FS) && inTitlesDir(source);
			if (!removable)
				kept++;
			else if (inUse)
			{
				libretro_remove_on_unload(source);
				deferred++;
			}
			else
			{
				const bool removed = FileStream::RemoveAll(source);
				cemuLog_log(LogType::Force, "install: removed {}{}", _pathToUtf8(source), removed ? "" : " (not all of it could be)");
			}
		}
	}

	// A disc image or .wua goes only when every title it holds is installed:
	// Install Content takes the update and DLC out of a .wua that holds the
	// game as well, and that one stays
	// A disc image's key file beside it (<image>.key) is part of it: it goes
	// with the image, and only then (Shoegzer, #30)
	auto keyBeside = [](const fs::path& image) {
		fs::path key = image;
		key.replace_extension(".key");
		return key != image && FileStream::IsRegularFile(key) ? key : fs::path();
	};
	for (const auto& [archive, doneIds] : archives)
	{
		bool all = true;
		for (const TitleInfo& t : TitleConverter::TitlesInContent(archive))
			all = all && doneIds.count(t.GetAppTitleId()) != 0;
		if (!all)
		{
			kept++;
			continue;
		}
		if (haveRunning && _utf8ToPath(s_game_path).lexically_normal() == archive.lexically_normal())
		{
			libretro_remove_on_unload(archive);
			if (const fs::path key = keyBeside(archive); !key.empty())
				libretro_remove_on_unload(key);
			deferred++;
			continue;
		}
		const fs::path key = keyBeside(archive);
		const bool removed = FileStream::Remove(archive);
		cemuLog_log(LogType::Force, "install: removed {}{}", _pathToUtf8(archive), removed ? "" : " (it could not be)");
		if (!key.empty() && removed)
		{
			const bool keyRemoved = FileStream::Remove(key);
			cemuLog_log(LogType::Force, "install: removed {}{}", _pathToUtf8(key), keyRemoved ? "" : " (it could not be)");
		}
	}

	// So the title list knows the installed copies, without waiting for
	// the next start.
	CafeTitleList::Refresh();

	std::string summary;
	if (s_convert_cancel.load())
		summary = "Install cancelled. ";
	summary += fmt::format("Installed {}", installed);
	if (upToDate)
		summary += fmt::format(", {} already installed", upToDate);
	if (deferred)
		summary += fmt::format(", {} removed from titles when the game is closed (in use)", deferred);
	if (kept)
		summary += fmt::format(", {} kept in titles", kept);
	if (fromContent && !s_convert_cancel.load() && failed == 0)
		summary += " - close the content and load the game";
	if (failed)
		summary += fmt::format(", {} failed - {}", failed, lastError);
	libretro_set_convert_status(summary);
	cemuLog_log(LogType::Force, "install: {}", summary);
	s_convert_finished = true;
}

// Whether the running title is known, and its base title id: its update and
// DLC are mounted from where they are, so they are removed only once it closes.
static bool libretro_running_base_title(TitleId& runningBase)
{
	runningBase = 0;
	if (!s_game_loaded || s_game_path.empty())
		return false;
	TitleInfo running{_utf8ToPath(s_game_path)};
	return running.IsValid() && CafeTitleList::FindBaseTitleId(running.GetAppTitleId(), runningBase);
}

static void libretro_start_install(std::vector<TitleInfo> found, bool removeSource, bool fromContent)
{
	s_convert_finished = false;
	s_convert_cancel = false;
	s_convert_mode.store(true);
	libretro_update_convert_visibility();

	TitleId runningBase = 0;
	const bool haveRunning = libretro_running_base_title(runningBase);

	if (s_convert_thread.joinable())
		s_convert_thread.join();
	s_convert_thread = std::thread(libretro_install_titles, std::move(found), removeSource, fromContent, haveRunning, runningBase);
}

// Preparing the title and starting it. Split out of libretro_launch_game so
// that a reset can do it again without CemuCommonInit, which initialises the
// emulated machine itself and is not something to run twice.
// Puts the frame gate back the way a run starts with. A close does this as part
// of resetting everything else, but a reset does not go through that path: it
// releases the gate on its way down - which it must, or the cores would sit in
// it waiting for a frame that is not coming - and nothing put it back. So the
// title that followed a reset ran with the gate permanently open: no frame
// pacing, and no pause either, because pausing in a libretro core is the
// frontend not calling retro_run and the gate is what turns that into the
// emulator standing still.
static void libretro_frame_gate_rearm()
{
	s_gate_released.store(false, std::memory_order_release);
	s_gate_tokens.store(1, std::memory_order_release);
	s_gate_hold_open.store(0, std::memory_order_release);
	retro_eventcount_notify(&s_gate_wake);
}

// launchTitleId: a title the emulated process asked for, where 0 is the
// content's own
static void libretro_prepare_and_launch_title(uint64 launchTitleId)
{
	libretro_frame_gate_rearm();
	// The account comes in here, on a reset as on a start. act read the
	// accounts once per process before, at the first title's first request,
	// so a reset - and on Windows, where the library stays loaded, every later
	// start too - kept the account the first title ran as.
	if (s_pending_account)
		GetConfig().account.m_persistent_id = s_pending_account;
	libretro_apply_account_name_file(true);
	iosuAct_forgetAccounts();
	fs::path gamePath = _utf8ToPath(s_game_path);
	CafeSystem::PREPARE_STATUS_CODE status;

	// Try as a title first (WUD/WUX/WUA/folder)
	TitleInfo launchTitle{gamePath};
	if (launchTitleId)
	{
		libretro_log(RETRO_LOG_INFO, "preparing the title the emulated process asked for (%016llx)\n", (unsigned long long)launchTitleId);
		status = CafeSystem::PrepareForegroundTitle(launchTitleId);
	}
	else if (launchTitle.IsValid())
	{
		libretro_log(RETRO_LOG_INFO, "Valid title detected, launching via TitleId\n");

		CafeTitleList::AddTitleFromPath(gamePath);
		libretro_log(RETRO_LOG_INFO, "waiting for the mandatory title scan\n");
		CafeTitleList::WaitForMandatoryScan();

		TitleId baseTitleId;
		if (!CafeTitleList::FindBaseTitleId(launchTitle.GetAppTitleId(), baseTitleId))
		{
			libretro_log(RETRO_LOG_ERROR, "Could not find base title ID\n");
			return;
		}

		libretro_log(RETRO_LOG_INFO, "preparing foreground title\n");
		status = CafeSystem::PrepareForegroundTitle(baseTitleId);
	}
	else
	{
		// Fall back to standalone RPX/ELF
		CafeTitleFileType fileType = DetermineCafeSystemFileType(gamePath);
		if (fileType == CafeTitleFileType::RPX || fileType == CafeTitleFileType::ELF)
		{
			libretro_log(RETRO_LOG_INFO, "Launching as standalone RPX/ELF\n");
			status = CafeSystem::PrepareForegroundTitleFromStandaloneRPX(gamePath);
		}
		else
		{
			// Which check turned it down and what it found, rather than a bare
			// "Unsupported file format": a .wua that will not open says why
			const std::string why = launchTitle.GetInvalidDescription();
			cemuLog_log(LogType::Force, "Cannot start \"{}\": {}", _pathToUtf8(gamePath), why);
			libretro_show_message(RETRO_LOG_ERROR, 10000, "Cannot start this content: " + why);
			return;
		}
	}

	if (status != CafeSystem::PREPARE_STATUS_CODE::SUCCESS)
	{
		libretro_log(RETRO_LOG_ERROR, "Failed to prepare game (status %d)\n", (int)status);
		return;
	}

	// The profile is loaded now, so the options it owns can be set for good.
	libretro_apply_profile_options();

	// Launch the title
	libretro_log(RETRO_LOG_INFO, "launching the foreground title\n");
	CafeSystem::LaunchForegroundTitle();

	// Wait for GPU init
	libretro_log(RETRO_LOG_INFO, "waiting for GPU init\n");
	// Under OpenGL the GPU is a cothread of this thread (Latte.h), and getting
	// there - graphic packs, the shader cache - is work this thread does by
	// running it.
	// Otherwise the GPU thread says when it is done, or gone (LatteGpuWake).
	if (Latte_IsGpuCothread())
	{
		while (!g_isGPUInitFinished && Latte_IsGpuThreadAlive())
			Latte_ServeGpu();
	}
	else
		LatteGpuWake_WaitUntil([] { return g_isGPUInitFinished.load() || !Latte_IsGpuThreadAlive(); });

	// Keep TV screen as default (DRC is black for some games)

	s_emu_initialized = true;
	s_game_loaded = true;

	// The title is mounted, so its memory exists and can be described to the
	// frontend - this is what makes RetroArch's cheat search and memory viewer
	// work at all.
	libretro_publish_memory_maps();

	libretro_log(RETRO_LOG_INFO, "Game loaded successfully - %s\n", CafeSystem::GetForegroundTitleName().c_str());
}

static void libretro_launch_game()
{
	if (s_game_path.empty() || s_emu_initialized)
		return;

	libretro_log(RETRO_LOG_INFO, "Initializing emulator...\n");

	// Initialize emulator common systems. A crash is logged by Cemu's handlers
	// and then the frontend's, or the system's, to report: the process is not
	// the core's to end.
	ExceptionHandler_HandCrashesToPrevious();
	CemuCommonInit();
	s_cafe_system_initialized = true;

	// CafeSystem::Initialize only runs the once, so a second title inherits
	// whatever the first one left behind - and retro_deinit stops the
	// deprecated IOSU workers, which a frontend calls when content is closed
	// and not only when it is done with this core. Without this, the second
	// title in a session pushes its first act request into a queue with no
	// reader, the emulated thread that made it is suspended waiting for a reply
	// that cannot come, and the title sits at a black screen for good. That was
	// the second-run hang, reported from the other end and cornered from a
	// thread snapshot.
	if (s_system_services_stopped)
	{
		cemuLog_log(LogType::Force, "[libretro] restarting the IOSU services stopped by the last deinit");
		CafeSystem::RestartDeprecatedIOSUServices();
		s_system_services_stopped = false;
	}

	libretro_log(RETRO_LOG_INFO, "common init done\n");

	// An update or DLC loaded as content is installed, not booted. The core
	// stays loaded with the progress on screen until the frontend closes it.
	if (s_install_content)
	{
		libretro_log(RETRO_LOG_INFO, "the content is an update or DLC - installing it into mlc01\n");
		std::vector<TitleInfo> content;
		content.emplace_back(_utf8ToPath(s_game_path));
		libretro_set_convert_status("Installing...");
		libretro_start_install(std::move(content), false, true);
		return;
	}

	// Load graphic packs (includes workarounds like NSMBU crash fix)
	{
		fs::path gpPath = ActiveSettings::GetUserDataPath("graphicPacks");
		cemuLog_log(LogType::Force, "Searching for graphic packs in: {}", _pathToUtf8(gpPath));
		bool exists = FileStream::Exists(gpPath);
		cemuLog_log(LogType::Force, "Graphic packs directory exists: {}", exists);
	}
	libretro_setup_graphic_packs();
	// Apply core options before launch
	libretro_apply_core_options();

	// AXOut_init creates the audio device when the title starts it, with the
	// block size AX actually feeds.
	s_audio_submission_allowed = true;

	// Hand each WPAD channel the libretro pad its port was set to
	libretro_setup_controllers();

	// Prepare the game
	libretro_prepare_and_launch_title();

	// The toy bases' spots, now that the options say which bases are on.
	if (!s_install_content)
		libretro_toys_publish();
}


// True once the frontend has taken its graphics context apart. On exit that
// happens *before* retro_unload_game, and everything Cemu does to tear down its
// renderer - the final command buffer submit in ~VulkanRenderer, every vkDestroy
// in the caches - goes through a device that no longer exists. Code that would
// touch the GPU during teardown asks here first.
static std::atomic_bool s_frontend_context_gone{false};

// Runs on: anything. Set from the frontend's thread in context_destroy and
// read by the GPU thread and the shader cache loader, which is why it is an
// atomic and not a bool.
bool libretro_gpu_context_gone()
{
	return s_frontend_context_gone.load(std::memory_order_acquire);
}

// Builds the renderer that wraps the frontend's device. Called from
// context_reset the first time, and again from retro_reset: stopping a title
// stops the GPU thread with it, and LatteThread_Exit deletes the renderer and
// releases g_renderer on its way out (LatteThread.cpp). A restart then starts a
// new Latte thread whose first act is g_renderer->Initialize() - on a null
// pointer, which is a fault inside Latte_ThreadEntry and nothing else.
static void libretro_create_renderer()
{
	// A context restore finds one already built and leaves it alone.
	if (!g_renderer)
	{
#ifdef ENABLE_VULKAN
		if (s_graphics_api == SelectedGraphicsAPI::Vulkan)
		{
			// Get Vulkan HW render interface from RetroArch
			const struct retro_hw_render_interface* iface = nullptr;
			if (environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &iface) && iface &&
				iface->interface_type == RETRO_HW_RENDER_INTERFACE_VULKAN)
			{
				s_vk_interface = (const struct retro_hw_render_interface_vulkan*)iface;
				LibretroVkQueue::SetInterface(s_vk_interface);
				libretro_log(RETRO_LOG_INFO, "Got Vulkan HW render interface (device=%p queue=%p)\n",
					(void*)s_vk_interface->device, (void*)s_vk_interface->queue);

				// Create VulkanRenderer using the shared device
				auto vkRenderer = new VulkanRenderer(
					s_vk_interface->instance,
					s_vk_interface->gpu,
					s_vk_interface->device,
					s_vk_interface->queue,
					s_vk_interface->queue_index);
				g_renderer.reset(vkRenderer);
				cemuLog_log(LogType::Force, "[libretro] renderer created");

				// Create presentation image, at the output size (see s_out_width)
				if (!s_out_size_taken)
				{
					s_out_width = s_wanted_out_width;
					s_out_height = s_wanted_out_height;
					s_out_size_taken = true;
					libretro_publish_tv_start_size();
				}
				vkRenderer->CreatePresentationImage(s_out_width, s_out_height);

				libretro_log(RETRO_LOG_INFO, "VulkanRenderer created with shared device\n");
			}
			else
			{
				libretro_log(RETRO_LOG_ERROR, "Failed to get Vulkan HW render interface\n");
			}
		}
#ifdef ENABLE_OPENGL
		else
#endif
#endif
#ifdef ENABLE_OPENGL
		{
			s_gl_callbacks = std::make_unique<LibretroGLCanvasCallbacks>();
			g_renderer = std::make_unique<OpenGLRenderer>();
		}
#endif
	}
	// A GPU thread parked at the gate for a renderer sleeps until told
	Latte_NotifyRendererChanged();
}

// Runs on: the frontend's thread, inside retro_run or the load that precedes
// it - never the GPU thread, which is why everything it does to that thread is
// done by asking rather than by calling.
static void libretro_context_reset()
{
	// In Cemu's own log, not only the frontend's: log.txt is what a bug report
	// carries, and "did the context come back" was not answerable from it.
	cemuLog_log(LogType::Force, "[libretro] the frontend has given us a graphics context");

	s_hw_render_initialized = true;
	// A context exists again, so GPU teardown is allowed again.
	s_frontend_context_gone = false;

	// Reset frontend GL objects - context was recreated, old objects are invalid
	s_gl_frame_fbo = 0; // went with the context

	libretro_create_renderer();

	// After the renderer, never before it. A GPU thread let go while g_renderer
	// is still null wakes into a run with nothing to render on: it either reads
	// that as its run being over and leaves, or - before the stop signal knew
	// about it - dereferenced the null. The thread's own rebuild runs off the
	// back of this release and needs the renderer to already be there.
	Latte_ReleaseGpuPause();

	// From this point on a GPU device/renderer may exist and normal C++ static-destructor
	// teardown of this DLL is unsafe (see retro_unload_game / retro_deinit). Mark it so a
	// later load failure still gets the renderer torn down rather than left behind.
	if (g_renderer)
		s_gpu_context_created = true;

	// Set window info
	auto& windowInfo = WindowSystem::GetWindowInfo();
	// The blit into the presentation image fills the window, so the window is
	// the output size.
	windowInfo.width = libretro_out_width();
	windowInfo.height = libretro_out_height();
	windowInfo.phys_width = libretro_out_width();
	windowInfo.phys_height = libretro_out_height();
	windowInfo.dpi_scale = 1.0;
	windowInfo.app_active = true;

	// The title is not started here. It starts on the frontend's own thread,
	// inside the first retro_run, and that call does not return until it is
	// running - see the handshake there for why.
}

// Runs on: the frontend's thread, the same one as context_reset.
static void libretro_context_destroy()
{
	// This is the close, so the title goes down here, while there is still a
	// renderer to go down with.
	//
	// Upstream's ShutdownTitle stops the scheduler first and the GPU thread
	// second. That order is what lets it finish: a guest thread waiting on the
	// GPU is still being served while the scheduler winds down, so it reaches a
	// yield point and the join returns. This core could not use that order,
	// because context_destroy runs before retro_unload_game and took the
	// renderer with it - and a guest thread that polls the GPU rather than
	// sleeping on it then never yields. That is the join on core 1 that never
	// came back in sco's logs: 26 threads WAITING and one RUNNING.
	//
	// What made this impossible was not knowing whether a context_destroy was a
	// close or something the frontend does with a title still running, like a
	// fullscreen toggle. hunterk confirmed there is nothing left that calls it
	// with cache_context set - which this core sets on both the GL and the
	// Vulkan path - other than unloading content, exiting, and a real device
	// loss. All three end the title anyway, so it is treated as the close.
	//
	// If that assumption is ever wrong, the symptom is a title that stops on a
	// frontend operation it should have survived, and the line below says when
	// it happened.
	if (s_game_loaded)
	{
		cemuLog_log(LogType::Force, "[libretro] the graphics context is going away, which is the close: stopping the title first, scheduler before GPU thread");

		// The same stop as the one the close and a reset use, rather than a
		// copy of it: it wakes anything parked at the frame gate before
		// ShutdownTitle joins the GPU thread, and it is the one place that
		// knows what stopping a title takes. Its two Latte calls are no-ops
		// here - nothing has asked for a pause or a renderer rebuild yet,
		// because the handshake below is what starts that.
		libretro_stop_title();

		cemuLog_log(LogType::Force, "[libretro] the title is down; the context can go");
		// the title's decoder sessions went down with it, and with them every
		// decoder the frontend opened for us, as the interface asks
		if (const int open = H264::OpenFrontendDecoders())
			cemuLog_log(LogType::Force, "[libretro] {} H.264 decoder(s) of the frontend still open as the context goes", open);
	}
	else
	{
		cemuLog_log(LogType::Force, "[libretro] the graphics context is going away with no title loaded");
	}

	// Everything below runs with no title: either the close above stopped one,
	// or there was none to stop. What can still be alive is the GPU thread, and
	// it renders through the frontend's device - carrying on through the
	// teardown either wedges it on a lock or faults inside the driver - so it
	// is parked at a command boundary before the context goes.
	//
	// Bounded: if the GPU thread is stuck somewhere it cannot reach the gate,
	// a frozen frontend would be worse than the race we are closing.
	//
	// The gate has to be held open for the length of this handshake: parking is
	// something the GPU thread does for itself at a command boundary, and a
	// thread the frame gate is holding never reaches one. Waiting for a parked
	// thread to park is a wait that always times out.
	libretro_frame_gate_hold_open(true);
	// Before the pause, because the gate is where it happens: the GPU thread
	// hands back everything it built on this context on its way into the park.
	// This is the last moment that is possible - a close arrives after
	// context_destroy, with the device already gone - so a teardown that does
	// not happen here does not happen at all, and what used to follow was the
	// objects being forgotten rather than freed.
	Latte_RequestGpuTeardownForContextLoss();
	Latte_RequestGpuPause();
	// Nothing to wait for if there is no thread: a close sets the stop signal
	// before the frontend takes its context apart, so by the time this runs the
	// GPU thread may already have left through one of its own stop checks - and
	// it tore the context's contents down on the way out. Waiting for that
	// thread to park is waiting for nobody, which is exactly how this path used
	// to end a close: half a second at the gate, then the process.
	if (!Latte_IsGpuThreadAlive())
	{
		Latte_CancelGpuTeardownForContextLoss();
		Latte_ReleaseGpuPause();
		libretro_frame_gate_hold_open(false);
		if (!libretro_wait_for_gpu_handover("the GPU thread was already gone when the context went away"))
			cemuLog_log(LogType::Force, "[LatteThread] the GPU thread was already gone when the context went away");
		s_hw_render_initialized = false;
		s_gl_frame_fbo = 0; // went with the context
		s_frontend_context_gone = true;
		return;
	}

	// No check for a GPU thread that was created but has not run its first line
	// yet, and none for one still inside the renderer's bring-up. Both were
	// real - the second is where the Mali abort came from - and both belong to
	// a startup that ran on a thread of its own. It runs in the first retro_run
	// now, on the frontend's thread, and Latte_Start does not return until the
	// GPU thread has reported its init finished. This function arrives on that
	// same thread, so by the time it can run there is either no GPU thread at
	// all or one that is past both windows.
	//
	// Two waits below, because they are two questions and only one of them is about
	// liveness. Reaching the gate is the thread answering at all - it happens
	// at a command boundary, so half a second is generous and a thread that
	// misses it is stuck inside a command handler.
	// A thread on its way out is the second way this ends, and not a failure:
	// a close sets the stop signal first, so the thread that reads it leaves
	// through LatteThread_Exit and runs the same teardown there. Waiting for a
	// gate it will never reach is how that turned into the whole budget spent
	// and then the teardown racing the device's destruction.
	const auto gateDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
	libretro_gpu_wait_until([] { return Latte_IsGpuAtPauseGate() || !Latte_IsGpuThreadAlive(); }, gateDeadline);
	if (!Latte_IsGpuAtPauseGate())
	{
		// It may still arrive, so the request is withdrawn rather than left
		// standing: a teardown that runs after this point would hand back a
		// context that is already gone, and the pause would hold the thread
		// for a frontend that has stopped waiting.
		Latte_CancelGpuTeardownForContextLoss();
		Latte_ReleaseGpuPause();
		libretro_frame_gate_hold_open(false);
		if (!libretro_wait_for_gpu_handover("the GPU thread left instead of reaching the pause gate"))
			libretro_gpu_thread_late("the GPU thread did not reach the pause gate before the graphics context went away");
		s_hw_render_initialized = false;
		s_gl_frame_fbo = 0; // went with the context
		s_frontend_context_gone = true;
		return;
	}
	// Finishing there is work rather than an answer: freeing every texture,
	// shader and pipeline this run built and then destroying the renderer.
	// Measured between 120 ms and over half a second on the same title, which
	// is why it had a budget of its own after the first version put both
	// questions behind one half-second wait and aborted on a teardown that was
	// simply still going. Ten seconds is long enough that only a wedge reaches
	// it.
	const auto parkDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	libretro_gpu_wait_until([] { return Latte_IsGpuParked(); }, parkDeadline);
	libretro_frame_gate_hold_open(false);
	if (!Latte_IsGpuParked())
	{
		// Reached the gate and is still working there, ten seconds in. Nothing
		// to withdraw - the teardown is already running - so this is only said
		// out loud; what it is freeing belongs to a context that is about to go,
		// and the unload deletes whatever is left.
		libretro_gpu_thread_late("the GPU thread reached the pause gate but did not finish handing the graphics context back");
	}
	if (Latte_GpuTeardownForContextLossDone())
		libretro_log(RETRO_LOG_INFO, "handed the core's GPU objects back before the context went away\n");

	s_hw_render_initialized = false;
	s_gl_frame_fbo = 0; // went with the context
	s_frontend_context_gone = true;

	// Nothing is left to clean up here: the GPU thread gave the context its
	// contents back on the way into the park, including the renderer itself.
}

// A .wud/.wux is encrypted, and without its disc key nothing downstream says so
// in a way anyone can act on: the mount fails, the title scan then finds no
// title, and what reaches the user is "could not find base title ID" - which
// reads like the file is broken rather than like a key is missing.
//
// The question is cheap to ask here, and asking it before anything else in the
// load means the answer can be a refused load with a sentence naming the file
// and the key file that was searched, rather than a black screen several
// seconds later. FindDiscKey is the same call the mount would make.
static bool libretro_disc_key_available(const fs::path& gamePath)
{
	std::string ext = _pathToUtf8(gamePath.extension());
	std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
	if (ext != ".wud" && ext != ".wux")
		return true;

	// read again at every load: a key added to keys.txt since the last one
	// counts without a restart
	KeyCache_Prepare(true);

	// FindDiscKey decrypts the partition header to recognise a key, and the two
	// AES entry points are function pointers that stay null until AES128_init
	// picks an implementation. The emulator does that in CemuCommonInit, which
	// runs from the first retro_run - after this, and only if this lets the load
	// through. Asking here therefore means asking before the crypto exists:
	// with a key to try, the first one dereferences a null pointer and takes
	// the process down before Cemu has even opened its log.
	// It is idempotent, so CemuCommonInit calling it again later is no matter.
	AES128_init();

	NCrypto::AesKey discTitleKey;
	bool imageOpened = false;
	KeyCacheSearch search;
	if (FSTVolume::FindDiscKey(gamePath, discTitleKey, &imageOpened, &search))
		return true;

	// The image would not open or its header would not read: whatever is wrong
	// with it, a missing key is not it, and saying so would send the user off
	// editing keys.txt for nothing. Let the normal load path report it.
	if (!imageOpened)
		return true;

	const fs::path keysPath = ActiveSettings::GetUserDataPath("keys.txt");
	libretro_show_message(RETRO_LOG_ERROR, 10000, KeyCache_DescribeMissing(gamePath, keysPath, search));
	return false;
}

static void RETRO_CALLCONV libretro_keyboard_event(bool down, unsigned keycode, uint32_t character, uint16_t modifiers);

// The Wii U Menu installed in mlc01 by a system dump: its executable, the
// region's own title (US 10040100, EU 10040200, JP 10040000, the first found),
// or empty when there is none. Cemu boots it as any title from its .rpx.
static fs::path libretro_wiiu_menu_path()
{
	static constexpr const char* kMenus[] = {"10040100", "10040200", "10040000"};
	std::error_code ec;
	for (const char* id : kMenus)
	{
		fs::path rpx = s_mlc_path / "sys" / "title" / "00050010" / id / "code" / "men.rpx";
		if (fs::is_regular_file(rpx, ec))
			return rpx;
	}
	return {};
}

RETRO_API bool retro_load_game(const struct retro_game_info* game)
{
	// No content: the Wii U Menu, the way the console boots with no disc in it.
	const char* content_path = game && game->path && *game->path ? game->path : s_wiiu_menu_path.c_str();
	if (!*content_path)
	{
		libretro_log(RETRO_LOG_ERROR, "no content, and no Wii U Menu installed in mlc01 (sys/title/00050010/1004x100) to boot instead\n");
		return false;
	}
	if (content_path == s_wiiu_menu_path.c_str())
		libretro_log(RETRO_LOG_WARN, "no content: booting the Wii U Menu, %s\n", content_path);

	// Before the renderer, the context and the title: a load that cannot
	// possibly succeed should fail while the frontend is still in a position to
	// say so and stay in its menu.
	if (!libretro_disc_key_available(_utf8ToPath(content_path)))
		return false;

	libretro_reset_install_switches();

	// Joypad ids past the RetroPad's sixteen, only where the frontend means them
	{
		unsigned count = 0;
		s_joypad_ids = environ_cb(RETRO_ENVIRONMENT_GET_JOYPAD_ID_COUNT, &count) && count > 16 ? count : 16;
		libretro_log(RETRO_LOG_INFO, "input: %u joypad ids%s\n", s_joypad_ids,
			s_joypad_ids > RETROXR_JOYPAD_ID_HOME ? " (HOME on the GamePad and Pro Controller)" : ", no HOME on the GamePad or Pro Controller");
	}

	// Keys for the software keyboard, and for the name entry of Rename Active Account
	{
		struct retro_keyboard_callback keyboard{libretro_keyboard_event};
		environ_cb(RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK, &keyboard);
	}

	// The frontend's microphone for the GamePad's: opened only when the
	// title opens the GamePad's, on only while it has it open
	{
		struct retro_microphone_interface mic{};
		mic.interface_version = RETRO_MICROPHONE_INTERFACE_VERSION;
		const bool got = environ_cb(RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE, &mic) &&
			mic.interface_version == RETRO_MICROPHONE_INTERFACE_VERSION;
		libretro_mic_init(got ? &mic : nullptr);
		libretro_log(RETRO_LOG_INFO, "microphone: %s\n", got ? "the frontend's" : "none from the frontend");
	}

	// Re-decided below for this load; a stale value from a previous one would
	// hide a frontend that cannot give this core a context the second time.
	s_use_hw_render = false;

	// 5.1 when asked for and RetroArch has multi-channel output (asked once,
	// at load); otherwise the audio goes out as stereo
	{
		static retro_audio_sample_multi_callback s_multi{};
		s_multi = {};
		const char* channels = libretro_get_option_value("cemu_audio_channels");
		const bool surround = channels && libretro_iequals(channels, "surround");
		if (surround &&
			!(environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_SAMPLE_BATCH_MULTI, &s_multi) && s_multi.batch_int16))
		{
			libretro_log(RETRO_LOG_WARN, "audio: the frontend has no multi-channel output, 5.1 is mixed down to stereo\n");
			s_multi = {};
		}
		LibretroAudioAPI::SetOutput(s_multi.batch_int16 ? 6 : 2, s_multi.batch_int16
			? +[](const int16_t* data, size_t frames, unsigned ch, unsigned layout) -> size_t {
				return s_audio_submission_allowed && data && frames > 0 ? s_multi.batch_int16(data, frames, ch, layout) : 0;
			}
			: nullptr);
		libretro_log(RETRO_LOG_INFO, "audio: %u channels to the frontend\n", s_multi.batch_int16 ? 6u : 2u);
	}

	// Audio Thread: asked for at load, as the frontend takes the callback
	// only then; a frontend without it keeps the audio with the frames
	{
		const char* v = libretro_get_option_value("cemu_audio_thread");
		bool threaded = false;
		libretro_parse_enabled_disabled(v ? v : "disabled", threaded);
		s_audio_thread_active = false;
		if (threaded)
		{
			struct retro_audio_callback cb{libretro_audio_thread_pull, libretro_audio_thread_state};
			if (!environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_CALLBACK, &cb))
			{
				libretro_log(RETRO_LOG_WARN, "audio: the frontend has no audio thread for cores, the audio stays with the frames\n");
				threaded = false;
			}
		}
		LibretroAudioAPI::SetThreadMode(threaded);
		libretro_log(RETRO_LOG_INFO, "audio: %s\n", threaded ? "on RetroArch's audio thread, AX by the clock" : "handed over with each frame");
	}

	// Set up pixel format
	enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
	if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt))
	{
		libretro_log(RETRO_LOG_ERROR, "XRGB8888 pixel format not supported\n");
		return false;
	}

	// Set up HW render context based on selected graphics API
#ifdef ENABLE_VULKAN
	if (s_graphics_api == SelectedGraphicsAPI::Vulkan)
	{
		// Set negotiation interface so RetroArch lets us create the VkDevice:
		// version 2 where the frontend takes it, so that it adds its own
		// device extensions (Reflex's among them), version 1 otherwise
		struct retro_hw_render_context_negotiation_interface negotiationSupport{};
		negotiationSupport.interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
		negotiationSupport.interface_version = 0;
		if (!environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &negotiationSupport))
			negotiationSupport.interface_version = 0;
		environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE,
			(void*)LibretroVk_NegotiationInterface(negotiationSupport.interface_version, log_cb));

		s_hw_render.context_type = RETRO_HW_CONTEXT_VULKAN;
		s_hw_render.version_major = VK_API_VERSION_MAJOR(VK_API_VERSION_1_1);
		s_hw_render.version_minor = VK_API_VERSION_MINOR(VK_API_VERSION_1_1);
		s_hw_render.context_reset = libretro_context_reset;
		s_hw_render.context_destroy = libretro_context_destroy;
		// Keep the context across a video driver rebuild (fullscreen toggle,
		// av_info change). Every Vulkan object the renderer owns lives on the
		// frontend's device, so letting RetroArch throw that away mid-title
		// leaves the driver calling through freed memory.
		s_hw_render.cache_context = true;
		s_hw_render.debug_context = false;

		if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &s_hw_render))
		{
			s_use_hw_render = true;
			libretro_log(RETRO_LOG_INFO, "Vulkan HW render context requested\n");
		}
		else
		{
#ifdef ENABLE_OPENGL
			libretro_log(RETRO_LOG_WARN, "Vulkan not supported by frontend, falling back to OpenGL\n");
			s_graphics_api = SelectedGraphicsAPI::OpenGL;
			GetConfig().graphic_api = kOpenGL;
#else
			// Nothing to fall back to: a build without the OpenGL backend (macOS,
			// where Cemu uses Metal and Vulkan) has only this path.
			libretro_log(RETRO_LOG_ERROR, "Vulkan not supported by frontend and this core has no OpenGL backend\n");
			return false;
#endif
		}
	}
#ifdef ENABLE_OPENGL
	if (s_graphics_api == SelectedGraphicsAPI::OpenGL)
#endif
#endif
#ifdef ENABLE_OPENGL
	{
		// OpenGL path
		s_hw_render.context_type = RETRO_HW_CONTEXT_OPENGL_CORE;
		s_hw_render.version_major = 4;
		s_hw_render.version_minor = 5;
		s_hw_render.context_reset = libretro_context_reset;
		s_hw_render.context_destroy = libretro_context_destroy;
		s_hw_render.bottom_left_origin = true;
		s_hw_render.depth = true;
		s_hw_render.stencil = true;
		s_hw_render.cache_context = true;

		// A context of the core's own, which the frontend makes current around
		// every call into the core and puts its own back after. The renderer
		// keeps its GL state between frames and never asks GL what is bound,
		// so a context the frontend also draws its menu and shaders with would
		// change that state under it. Nothing else changes: the GPU still runs
		// on the frontend's thread, inside its calls (Latte.h).
		environ_cb(RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT, nullptr);

		if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &s_hw_render))
		{
			s_use_hw_render = true;
			libretro_log(RETRO_LOG_INFO, "Using OpenGL 4.5 HW rendering\n");
		}
		else
		{
			// Try lower GL version
			s_hw_render.context_type = RETRO_HW_CONTEXT_OPENGL_CORE;
			s_hw_render.version_major = 4;
			s_hw_render.version_minor = 1;
			if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &s_hw_render))
			{
				s_use_hw_render = true;
				libretro_log(RETRO_LOG_INFO, "Using OpenGL 4.1 HW rendering\n");
			}
			else
			{
				libretro_log(RETRO_LOG_ERROR, "HW rendering not available - OpenGL 4.1+ required\n");
				return false;
			}
		}
	}
#endif // ENABLE_OPENGL

	// Register input descriptors. These are the names a frontend puts on its
	// remapping screen and on an overlay button, so they have to say the same
	// thing the core actually does - they used to carry the same crossed-over
	// pair as the mapping did, which meant the remapper agreed with the bug.
	static const struct retro_input_descriptor input_desc[] = {
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,      "A" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,      "B" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,      "X" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,      "Y" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L,      "L" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R,      "R" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2,     "ZL" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2,     "ZR" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START,  "+" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "-" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,     "D-Pad Up" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,   "D-Pad Down" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,   "D-Pad Left" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT,  "D-Pad Right" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3,     "LS" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3,     "RS" },
		{ 0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X,     "Touchscreen X" },
		{ 0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y,     "Touchscreen Y" },
		{ 0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED, "Touchscreen Press" },
		{ 0, 0, 0, 0, NULL },
	};
	environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void*)input_desc);

	// Nothing above managed to set a hardware render context: the title would
	// never boot - the first retro_run starts it, and it will not start one
	// without a renderer to run on - and the frontend would be left with a core
	// that hands it no frames. Fail the load instead, so the frontend says so
	// rather than the user staring at a black screen.
	if (!s_use_hw_render)
	{
		libretro_log(RETRO_LOG_ERROR, "no hardware renderer available - this core needs a Vulkan (or OpenGL 4.1+) capable frontend\n");
		return false;
	}

	// Store the path. The title itself starts in the first retro_run, once
	// context_reset has built a renderer for it to run on.
	s_game_path = content_path;

	// An update's or DLC's title.tmd is content to install, not to boot.
	// Reading it decrypts it, and the crypto is otherwise set up only by
	// CemuCommonInit in the first retro_run; both calls are idempotent.
	{
		KeyCache_Prepare();
		AES128_init();
		// and it mounts the title, in the emulator's file system that
		// CafeSystem::Initialize sets up at the first launch in this process
		if (!s_cafe_system_initialized)
			fsc_init();
		TitleInfo content{_utf8ToPath(s_game_path)};
		const auto type = content.IsValid() ? TitleIdParser(content.GetAppTitleId()).GetType() : TitleIdParser::TITLE_TYPE::BASE_TITLE;
		s_install_content = type == TitleIdParser::TITLE_TYPE::BASE_TITLE_UPDATE || type == TitleIdParser::TITLE_TYPE::AOC;
	}

	// Whether the conversion options are declared at all depends on there being
	// somewhere to write, so the destinations have to be known before the list
	// is published: an option the core does not declare here is one the
	// frontend has no way of being told about later.
	//
	// Forced, because the answer belongs to this title - where it sits decides
	// whether "beside the content" is offered at all - and the previous one in
	// this process will have left its own behind.
	libretro_collect_wua_destinations(true);
	LibretroGraphicPacks_InstallBundled();
	libretro_collect_pack_options(s_game_path);
	if (environ_cb)
	{
		const bool hasReplacements = std::any_of(s_pack_options.begin(), s_pack_options.end(),
			[](const LibretroPackOption& option) { return !option.originalKey.empty(); });
		if (hasReplacements)
		{
			libretro_publish_core_options(environ_cb, false);
			libretro_default_replacements_to_originals();
		}
		libretro_publish_core_options(environ_cb);
	}
	libretro_update_convert_visibility();
	libretro_update_pack_visibility();

	// The frontend's NFC reader, for a title; content that is only installed
	// runs nothing to read a figure.
	if (!s_install_content)
		libretro_nfc_attach();

	// The GamePad's speaker on its own, for a frontend that can play it from
	// the GamePad (ControllerAudioInterface.h); otherwise it is mixed into the TV.
	{
		static retro_controller_audio_interface s_controller_audio{};
		s_controller_audio = {};
		const bool got = !s_install_content && environ_cb &&
			environ_cb(RETRO_ENVIRONMENT_GET_CONTROLLER_AUDIO_INTERFACE, &s_controller_audio) &&
			s_controller_audio.interface_version >= RETRO_CONTROLLER_AUDIO_INTERFACE_VERSION && s_controller_audio.push;
		LibretroAudioAPI::SetGamePadAudio(got ? s_controller_audio.push : nullptr, got ? s_controller_audio.frontend_data : nullptr);
		LibretroAudioAPI::SetGamePadPresent(libretro_gamepad_on_port1());
		libretro_log(RETRO_LOG_INFO, "GamePad speaker: %s\n", got
			? "played from the GamePad (controller audio interface)" : "mixed into the TV");
	}

	// Vulkan: context_reset is called by RetroArch after RETRO_HW_CONTEXT_VULKAN is set up

	return true;
}

RETRO_API bool retro_load_game_special(unsigned game_type, const struct retro_game_info* info, size_t num_info)
{
	return false;
}

// Closing content used to end the RetroArch process. The reason was real - the
// renderer draws through a Vulkan device the frontend owns, and tearing that
// down under a live GPU thread faults inside the driver - but the cost was the
// user's whole session, and a frontend is entitled to unload a core and carry
// on. So the order is: stop the title, which stops the GPU thread, and only
// then take the renderer apart. ~VulkanRenderer waits for the device to go idle
// and already knows to leave the device and instance themselves alone when they
// are not ours (m_useExternalDevice), so what it destroys is exactly what this
// core allocated.

// Stops one service.
static bool libretro_stop_service(const char* name, void (*stop)())
{
	// Inline, and with no deadline: every one of these services stops by
	// joining its own thread (IPCService::Stop), which is what upstream does
	// and what it expects to finish. The line before it is what turns a hang
	// into something findable - the log ends with the name of the service that
	// did not come back.
	cemuLog_log(LogType::Force, "[libretro] stopping the {} service", name);
	stop();
	libretro_log(RETRO_LOG_INFO, "%s service stopped\n", name);
	return true;
}

// CafeSystem::Shutdown() is what normally stops these, and calling it here
// hangs the frontend every time without saying which of the four does not come
// back (#17). One at a time instead, each with its own line in the log before
// it: a log that ends on one of those names the service that did not stop.
//
// Only ever once - mcp and fsa join their thread unconditionally, so a second
// pass would be a std::terminate on an already-joined thread.
static void libretro_stop_system_services()
{
	if (s_system_services_stopped || !s_cafe_system_initialized)
		return;
	s_system_services_stopped = true;

	libretro_stop_service("/dev/odm", &iosu::odm::Shutdown);
	libretro_stop_service("/dev/act", &iosu::act::Stop);
	libretro_stop_service("/dev/mcp", &iosu::mcp::Shutdown);
	libretro_stop_service("/dev/fsa", &iosu::fsa::Shutdown);
	// The deprecated IOSU workers (act, mcp, acp, nim) are started detached, so
	// there is no thread object left to join - but they do leave their loops
	// when asked, and now they say so, which is the half that was missing. What
	// used to be here waited 200 ms for the semaphore waiter count to reach
	// zero and carried on regardless, and a waiter count is not the question:
	// it counts threads blocked in the semaphore, not threads that have gone.
	//
	// They must be gone before the semaphores are destroyed at dlclose, or the
	// destructor blocks in pthread_cond_destroy() and the frontend hangs - and
	// a worker that outlives the request is one still answering ioctls for a
	// title that ended, which is the shape of every bug this evening.
	//
	// The one deadline left in this core, because these are the one set of
	// threads that cannot be joined: upstream detaches them and keeps no
	// handle. Five seconds, and then the process stops rather than leaving an
	// orphan answering ioctls - including save-data ones - for a title that has
	// ended, with the next run reading the same files.
	iosuIoctl_requestShutdown();
	if (!iosuIoctl_waitForWorkersToStop(5000))
	{
		libretro_fail_fast("IOSU",
			fmt::format("{} deprecated worker(s) did not stop when asked. They answer ioctls for a title that "
						"has ended, and the semaphores they are parked on are about to be destroyed.",
				iosuIoctl_runningWorkerCount()));
	}
	// They are gone, so the queues and their semaphores can go back to how init
	// left them rather than being handed to the next run with a shutdown's
	// worth of leftover posts in them.
	iosuIoctl_resetAfterWorkersStopped();

	// The modules' own hooks, which is where /dev/ccr_nfc joins its thread.
	// Without them that thread is still joinable when this library is unloaded,
	// and its std::thread destructor is a std::terminate with no stack to it -
	// the "terminate called without an active exception" on a clean exit.
	libretro_stop_service("IOSU modules", &CafeSystem::ShutdownIOSUModules);
}

RETRO_API void retro_unload_game()
{
	libretro_toys_detach();
	LibretroAudioAPI::SetGamePadAudio(nullptr, nullptr);
	libretro_nfc_detach();
	libretro_set_motion(false);
	// Every remote's sensors off; the ports' devices stay as the frontend set them.
	for (LibretroRemote& r : s_remotes)
		r.active = false;
	libretro_update_remote_sensors();
	// The next content takes the output size afresh from the option.
	s_out_size_taken = false;
	// The frontend drops the views map when content unloads; the next content
	// asks for the status afresh
	s_views_status = 0;
	s_views_status_supported = true;
	s_views_map_sent = false;
	s_views_map_rejected = false;
	libretro_reset_install_switches();

	// Before anything else: stop handing the frontend audio. This used to be
	// the line that mattered, back when Cemu's AX thread called the frontend
	// directly and could outlive the close. It no longer can: AX writes into
	// the ring and nothing but FlushAudio takes it out, from retro_run, on the
	// thread the frontend is standing on right now. So nothing can submit
	// between here and the end of this function, and the flag is kept for the
	// close the core asks for itself, where frames do still go out between the
	// request and the unload - see the SHUTDOWN in retro_run.
	s_audio_submission_allowed = false;

	// The title now starts inside retro_run, so a close cannot arrive while it
	// is starting - the frontend is in this core either way, and it is
	// in only one place at a time. What this flag still does is stop the frame
	// path once the close is under way.
	s_shutting_down = true;

	// A GPU device/renderer may have been created even if the title failed to finish
	// loading (s_game_loaded false), and that renderer still has to go.
	if (!s_game_loaded && !s_gpu_context_created)
	{
		// Nothing was torn down, so nothing is shutting down either: the flag
		// above belongs to this close and the next load has to start with it
		// clear, or retro_run skips every frame of a run that is fine.
		s_shutting_down = false;
		return;
	}

	// Whichever way it goes, this wakes anything still waiting on a frame that
	// is never coming: both of its paths call libretro_wake_frame_waiters.
	const bool stopped = libretro_stop_title();

	// With the GPU thread stopped, which notes them: the next content takes
	// the pictures' sizes Both Screens packs afresh, and has no frame to
	// describe until it draws one. The frame record has one writer, so not
	// while a title that would not stop still draws.
	for (int i = 0; i < 2; i++)
		s_screen_size[i].store(0, std::memory_order_relaxed);
	if (stopped)
	{
		s_frame_screens.Store(LibretroFrameScreens{});
		libretro_publish_tv_start_size();
	}

	if (!stopped)
	{
		// The teardown below runs anyway. A title that would not stop still has
		// threads submitting work through the device the renderer is about to
		// destroy, so this is where the process may fault - and that fault is the
		// bug, with a backtrace pointing at whatever would not park. Exiting here
		// instead would hide it behind a silent process death that no crash
		// reporter picks up.
		libretro_log(RETRO_LOG_ERROR,
			"the title did not stop; tearing the renderer down with threads still live\n");
	}

	// After the title, never before it: the input update thread and the emulated
	// controllers are reachable from guest code, and joining the thread and
	// resetting the pads underneath a title that is still running deadlocks the
	// core it was running on - measured, six hangs out of six. With the title
	// stopped nothing calls into them any more. Nothing else stops this thread,
	// and left alone it outlives the core: it kept running after RetroArch
	// dlclosed the library and took the process down with a fault in unmapped
	// memory, plus "terminate called without an active exception" from the
	// still-joinable std::thread.
	InputManager::instance().Shutdown();

#ifdef ENABLE_VULKAN
	// Before the renderer goes, not after: every one of these threads works
	// through it. The GPU thread's teardown does this for any run that had a
	// title in it, at context_destroy, with the device still alive - so what is
	// left for this is a load that built a renderer and never started one.
	if (s_graphics_api == SelectedGraphicsAPI::Vulkan)
	{
		// The same three stops the GPU thread's teardown makes, in the same
		// order, through the same upstream functions - see
		// Latte_TeardownGpuState. This is only the run where that teardown
		// never happened, which means no title ever started: the renderer was
		// built, its thread pools with it, and nothing was ever compiled on
		// them. They are asleep on their queues and leave as soon as they are
		// woken, so joining them here costs nothing and leaves nothing behind.
		RendererShaderVk::Shutdown();
		VulkanPipelineStableCache::GetInstance().Close();
		PipelineCompiler::CompileThreadPool_Stop();
	}
#endif

	// Not g_renderer.reset(): ~VulkanRenderer reaches back through
	// VulkanRenderer::GetInstance(), which reads g_renderer itself - the sampler
	// cache's destructor asks it for the logical device. reset() nulls the
	// stored pointer *before* it deletes, so those destructors would be handed a
	// null halfway through the teardown, which is a SIGSEGV in
	// ~VKRObjectSampler every time. Deleting first and releasing after keeps the
	// pointer valid for the whole destructor - the order the standalone build
	// unwinds in, where the renderer outlives its own teardown by construction.
	// Usually there is nothing here: the GPU thread gave the context its
	// contents back, the renderer included, before this was reached. What is
	// left for this is a load that built a renderer and never started a title,
	// so no GPU thread ever existed to tear it down.
	if (Renderer* renderer = g_renderer.get())
	{
		if (s_emu_initialized)
		{
			cemuLog_log(LogType::Force, "[libretro] destroying the renderer on unload");
			delete renderer;
		}
		else
		{
			// No title ever started, so the GPU thread never ran and never
			// initialised this renderer: its GL entry points were never loaded,
			// and on Vulkan its command buffer was never set up. Its destructor
			// cleans up exactly those - a call through a null pointer on
			// OpenGL, a fault inside the driver on Vulkan - after nothing more
			// than a content that failed to load. It holds nothing else, so it
			// is let go; the next load builds a new one.
			cemuLog_log(LogType::Force, "[libretro] the renderer was never initialised (no title started) - not destroying it");
		}
		(void)g_renderer.release();
	}

	// A GPU thread parked at the pause gate is asleep with no renderer to come
	// back to, and nothing here wakes it - the next thing that does is the
	// *next* title's context_reset, seconds later, by which point it is a
	// thread from a finished run running against a renderer that does not exist
	// yet. That is where the close-early-then-run-again crash came from. Waking
	// it now lets it see there is nothing to render on and leave while this is
	// still its own close.
	Latte_ReleaseGpuPause();
	// And then wait for it to actually go. Waking it is not the same as it
	// being gone: what it does next is LatteThread_Exit, and the teardown there
	// deletes whatever g_renderer points at. If this returns first, the
	// frontend is free to load the next title, whose context_reset builds a
	// renderer - and the straggler from the last run deletes that one, leaving
	// the new title with nothing to render on. What that looks like is a black
	// screen with no shader cache progress at all, and nothing in the log to
	// say why: the next run's renderer is deleted by a thread the last run was
	// supposed to have taken with it.
	//
	// By joining it, which is how every other thread on a terminate path is
	// waited for here and upstream. This is the one case Latte_Stop does not
	// cover - a thread that left through its own exit was never joined by
	// anyone - and there is nothing left for it to do but leave: it has no
	// renderer, so its own stop check takes it out at the next command
	// boundary.
	if (Latte_IsGpuThreadAlive() || Latte_IsGpuHandingContextBack())
		cemuLog_log(LogType::Force, "[LatteThread] waiting for the GPU thread from this run to finish leaving");
	Latte_JoinGpuThreadIfLeft();

#ifdef ENABLE_VULKAN
	// The title's pipeline cache file is closed now rather than at the next
	// title, so it is not left open (locked, on Windows) after the close. Only
	// with the GPU thread gone: it reads the file while the title starts.
	if (s_graphics_api == SelectedGraphicsAPI::Vulkan && !Latte_IsGpuThreadAlive()
		&& !VulkanPipelineStableCache::GetInstance().ReleaseCacheFile())
		cemuLog_log(LogType::Force, "[libretro] pipeline cache still in use at unload; kept open until the next title");
#endif

#ifdef ENABLE_OPENGL
	s_gl_callbacks.reset();
#endif
#ifdef ENABLE_VULKAN
	s_vk_interface = nullptr;
	LibretroVkQueue::SetInterface(nullptr);
#endif

	// Back to the state a fresh retro_load_game expects. s_initialized belongs to
	// retro_init/retro_deinit and is deliberately left alone.
	s_gpu_context_created = false;
	s_hw_render_initialized = false;
	s_emu_initialized = false;
	s_launch_attempted = false;
	s_reset_requested.store(false, std::memory_order_release);
	s_shutting_down = false;
	s_frame_ready = false;
	s_gate_released.store(false, std::memory_order_release);
	s_gate_tokens.store(1, std::memory_order_release);
	s_gate_hold_open.store(0, std::memory_order_release);
	s_ppc_process_exited = false;
	s_title_launch_requested.store(0, std::memory_order_release);
	// An install loaded as content has nothing else to wait for it
	if (s_install_content && s_convert_thread.joinable())
	{
		s_convert_cancel.store(true);
		s_convert_thread.join();
		s_convert_mode.store(false);
	}
	s_install_content = false;
	// The title is down, so what it had in use can go now
	libretro_run_removals();
	s_game_path.clear();
	// The destinations belong to the title that just stopped; the next load
	// works out its own.
	s_wua_destinations_collected = false;
	s_wua_destinations.clear();
	s_wua_unavailable_reason.clear();
	s_wua_convert_help.clear();
	s_gl_frame_fbo = 0; // went with the context
	// the title and its AX thread are down: nothing reads the microphone
	libretro_mic_deinit();

	libretro_log(RETRO_LOG_INFO, "content closed, core unloaded\n");
}

RETRO_API void retro_deinit()
{
	// retro_unload_game has normally already taken the renderer apart and cleared
	// these. If it has not - a frontend that deinits without unloading, or an
	// unload that bailed out - then a GPU device still exists and running this
	// library's static destructors is not safe.
	if ((s_emu_initialized || s_gpu_context_created) && log_cb)
		libretro_log(RETRO_LOG_ERROR,
			"deinit with a GPU device still alive - static teardown from here is not safe\n");

	// A conversion that is still running holds the title mounted, so it has to
	// stop before anything below takes the system apart.
	if (s_convert_thread.joinable())
	{
		s_convert_cancel.store(true);
		s_convert_thread.join();
	}
	s_convert_game_info.reset();

	// The IOSU services outlive a title on purpose - they belong to the system,
	// and ShutdownTitle leaves them alone - but they must not outlive the
	// library. They are stopped here rather than in retro_unload_game because
	// a frontend may load more content into the same core, and that content
	// still needs /dev/fsa.
	libretro_stop_system_services();

	// Anything still joinable when this library is unloaded is a std::terminate
	// in a static destructor, with no stack to explain it.
	//
	// CafeSystem::Shutdown would be the obvious thing to call here as well - it
	// is what joins the IOSU service threads (/dev/fsa, /dev/odm, MCP), which
	// ShutdownTitle leaves alone because they belong to the system rather than
	// to the title. It does not return: measured six times out of six, the
	// frontend never exits. Until those services can be stopped without
	// blocking, the threads are left as they are.
	CafeTitleList::Shutdown();

	// The TSC rate measurement runs for three seconds after the first
	// retro_run; a title that failed to start well within them left it
	// asleep in this library after the frontend had unloaded it, and it
	// crashed the frontend when it woke.
	PPCTimer_shutdown();

	// The shader cache writer is a thread owned by a static. Left to the
	// static's destructor, it is joined inside FreeLibrary under the loader
	// lock, which the thread needs in order to exit: the frontend hangs.
	FileCache_StopAsyncWriter();

	// What would otherwise outlive this library: the curl workers and the
	// network transfer thread are joined - the transfers the workers are in
	// ended by stopping the transfer thread - and the crash handlers go back
	// to the frontend's.
	nlibcurl::StopWorkers(http_xfer_deinit);
	http_xfer_deinit();
	ExceptionHandler_Shutdown();

	rumble_queue_free(s_vpad_rumble);
	s_vpad_rumble = nullptr;

	// last: this thread's own freed, and no thread's end runs into the
	// library once it is unloaded
	thread_end_deinit();

	s_initialized = false;
}

// ============================================================================
// Input mapping
// ============================================================================

// The Wii U's software keyboard (a name to type in Wind Waker HD, say). Cemu
// draws it with imgui, which this core does not have, so the title sat
// waiting on a keyboard nobody could see or use (NNshi). Its input, though, is Cemu's own: standalone
// feeds it the host keyboard, and so does this, from RetroArch's keyboard
// callback - with the text so far shown in RetroArch's OSD. Keys reach the
// core only with Game Focus on (Scroll Lock by default) where the keyboard
// also has hotkeys bound. For a setup with only a pad, Start accepts, and
// types the account's Mii name first if nothing has been typed.
static std::atomic_bool s_swkbd_text_changed{false};

// A key for the software keyboard, when the name entry has not taken it
static void libretro_software_keyboard_key(bool down, unsigned keycode, uint32_t character)
{
	if (!down || !s_game_loaded || !swkbd_hasKeyboardInputHook())
		return;
	if (keycode == RETROK_BACKSPACE)
		swkbd_keyInput(8);
	else if (keycode == RETROK_RETURN || keycode == RETROK_KP_ENTER)
		swkbd_keyInput(13);
	else if (character >= 32 && character != 127)
		swkbd_keyInput(character);
	else
		return;
	s_swkbd_text_changed = true;
}

static void libretro_update_software_keyboard()
{
	static bool s_was_active = false;
	static bool s_start_held = false;
	const bool active = s_game_loaded && swkbd_hasKeyboardInputHook();
	const bool start = s_port_state[0].buttons[RETRO_DEVICE_ID_JOYPAD_START] != 0;
	const bool start_pressed = start && !s_start_held;
	s_start_held = start;

	if (!active)
	{
		s_was_active = false;
		return;
	}
	if (!s_was_active)
	{
		s_was_active = true;
		s_swkbd_text_changed = false;
		libretro_show_message(RETRO_LOG_INFO, 6000,
			"Software keyboard: type with the keyboard (Game Focus on), Enter accepts. Start on the pad accepts, with the account's name if nothing is typed.");
	}
	if (start_pressed)
	{
		if (swkbd_getInputText().empty())
		{
			const uint32 persistentId = GetConfig().account.m_persistent_id;
			for (wchar_t c : Account::GetAccount(persistentId).GetMiiName())
				swkbd_keyInput((uint32)c);
		}
		swkbd_keyInput(13);
		s_swkbd_text_changed = true;
	}
	if (s_swkbd_text_changed.exchange(false))
		libretro_show_message(RETRO_LOG_INFO, 3000, "Keyboard: " + boost::nowide::narrow(swkbd_getInputText()) + "_");
}

// Rename Active Account: a name typed inside the core, since a core option
// cannot hold free text and a frontend's own keyboard is not offered to cores
// (Shoegzer, #28). Nothing of the core's is drawn over the picture, so the
// name so far is shown as the frontend's notification. A pad picks it a character at a time, the way an
// arcade's initials are entered; a keyboard types it, through the frontend's
// keyboard callback. The game gets no input while the entry is open. All of it
// is retro_run's: the keyboard callback, which may come on another thread,
// only queues the key.
static struct
{
	bool active = false;
	uint32 persistentId = 0;
	std::wstring text;
	bool accept = false, cancel = false, changed = false;
	bool held[16]{};
	int repeat = 0, shown = 0;
} s_name_entry;

// A line that replaces the one before it: the frontend's status message,
// which has one place on screen, where notifications would pile up.
static void libretro_show_status(unsigned durationMs, const std::string& text)
{
	unsigned version = 0;
	if (!environ_cb || !environ_cb(RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION, &version) || version < 1)
	{
		libretro_show_message(RETRO_LOG_INFO, durationMs, text);
		return;
	}
	struct retro_message_ext msg = {};
	msg.msg = text.c_str();
	msg.duration = durationMs;
	msg.priority = 3;
	msg.level = RETRO_LOG_INFO;
	msg.target = RETRO_MESSAGE_TARGET_OSD;
	msg.type = RETRO_MESSAGE_TYPE_STATUS;
	msg.progress = -1;
	environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &msg);
}

static const std::wstring kNameEntryCharacters =
	L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 -_.!?&+";

struct LibretroKeyEvent
{
	unsigned keycode;
	uint32_t character;
};

// Keys pressed, from the frontend's keyboard callback to retro_run, with no
// lock and nothing allocated; a burst past the ring's size loses its tail
static FixedQueue<LibretroKeyEvent, 64> s_key_events;

static void RETRO_CALLCONV libretro_keyboard_event(bool down, unsigned keycode, uint32_t character, uint16_t /*modifiers*/)
{
	if (down)
		s_key_events.push(LibretroKeyEvent{keycode, character});
}

// A key, in retro_run: the name entry's while it is open, else the software
// keyboard's
static void libretro_name_entry_key(unsigned keycode, uint32_t character)
{
	if (!s_name_entry.active)
	{
		libretro_software_keyboard_key(true, keycode, character);
		return;
	}
	if (keycode == RETROK_BACKSPACE)
	{
		if (!s_name_entry.text.empty())
			s_name_entry.text.pop_back();
	}
	else if (keycode == RETROK_RETURN || keycode == RETROK_KP_ENTER)
		s_name_entry.accept = true;
	else if (keycode == RETROK_ESCAPE)
		s_name_entry.cancel = true;
	else if (character >= 32 && character != 127 && character < 0xFFFF && s_name_entry.text.size() < 10)
		s_name_entry.text.push_back((wchar_t)character);
	else
		return;
	s_name_entry.changed = true;
}

static void libretro_update_name_entry()
{
	if (s_name_entry_requested.exchange(false) && !s_name_entry.active)
	{
		const uint32 persistentId = s_pending_account ? s_pending_account : GetConfig().account.m_persistent_id;
		Account account = Account::GetAccount(persistentId);
		if (account.GetPersistentId() != persistentId)
		{
			libretro_show_message(RETRO_LOG_WARN, 4000, "Cannot rename: the active account was not found");
			return;
		}
		s_name_entry.active = true;
		s_name_entry.persistentId = persistentId;
		s_name_entry.text = std::wstring(account.GetMiiName());
		s_name_entry.accept = s_name_entry.cancel = false;
		s_name_entry.changed = true;
		s_name_entry.repeat = 0;
		// what is held as the menu closes is not a press
		for (int i = 0; i < 16; i++)
			s_name_entry.held[i] = s_port_state[0].buttons[i] != 0;
	}
	// what was typed since the last frame
	for (LibretroKeyEvent key; s_key_events.peek2(key);)
		libretro_name_entry_key(key.keycode, key.character);
	if (!s_name_entry.active)
		return;

	bool pressed[16];
	for (int i = 0; i < 16; i++)
	{
		const bool down = s_port_state[0].buttons[i] != 0;
		pressed[i] = down && !s_name_entry.held[i];
		s_name_entry.held[i] = down;
	}
	// Up and Down repeat while held, after a third of a second
	const bool up = s_name_entry.held[RETRO_DEVICE_ID_JOYPAD_UP];
	const bool down = s_name_entry.held[RETRO_DEVICE_ID_JOYPAD_DOWN];
	bool step = pressed[RETRO_DEVICE_ID_JOYPAD_UP] || pressed[RETRO_DEVICE_ID_JOYPAD_DOWN];
	if (up != down)
	{
		if (++s_name_entry.repeat > 20 && s_name_entry.repeat % 4 == 0)
			step = true;
	}
	else
		s_name_entry.repeat = 0;
	if (step && up != down)
	{
		if (s_name_entry.text.empty())
			s_name_entry.text.push_back(kNameEntryCharacters[0]);
		else
		{
			const size_t count = kNameEntryCharacters.size();
			size_t at = kNameEntryCharacters.find(s_name_entry.text.back());
			if (at == std::wstring::npos)
				at = 0;
			else
				at = (at + (down ? 1 : count - 1)) % count;
			s_name_entry.text.back() = kNameEntryCharacters[at];
		}
		s_name_entry.changed = true;
	}
	if (pressed[RETRO_DEVICE_ID_JOYPAD_RIGHT] && s_name_entry.text.size() < 10)
	{
		s_name_entry.text.push_back(s_name_entry.text.empty() ? kNameEntryCharacters[0] : s_name_entry.text.back());
		s_name_entry.changed = true;
	}
	if (pressed[RETRO_DEVICE_ID_JOYPAD_LEFT] && !s_name_entry.text.empty())
	{
		s_name_entry.text.pop_back();
		s_name_entry.changed = true;
	}
	if (pressed[RETRO_DEVICE_ID_JOYPAD_START])
		s_name_entry.accept = true;
	if (pressed[RETRO_DEVICE_ID_JOYPAD_SELECT])
		s_name_entry.cancel = true;

	// Nothing of this reaches the game
	s_input_state = {};
	for (auto& port : s_port_state)
		port = {};

	if (s_name_entry.cancel)
	{
		s_name_entry.active = false;
		libretro_show_message(RETRO_LOG_INFO, 3000, "Account not renamed");
		return;
	}
	if (s_name_entry.accept)
	{
		s_name_entry.accept = false;
		std::wstring name = s_name_entry.text;
		while (!name.empty() && name.back() == L' ')
			name.pop_back();
		if (name.empty())
		{
			libretro_show_message(RETRO_LOG_WARN, 3000, "A name needs at least one character");
			return;
		}
		s_name_entry.active = false;
		Account account = Account::GetAccount(s_name_entry.persistentId);
		account.SetMiiName(name);
		if (const std::error_code ec = account.Save())
		{
			libretro_show_message(RETRO_LOG_ERROR, 6000, "Could not save the account's name: " + ec.message());
			return;
		}
		Account::RefreshAccounts();
		libretro_apply_account_name_file(false);
		libretro_publish_core_options(environ_cb);
		libretro_show_message(RETRO_LOG_INFO, 5000, fmt::format("Account {:08x} is now named {}",
			s_name_entry.persistentId, boost::nowide::narrow(name)));
		return;
	}
	// Shown again before it runs out, so it stays up while the entry is open
	if (s_name_entry.changed || ++s_name_entry.shown >= 120)
	{
		s_name_entry.changed = false;
		s_name_entry.shown = 0;
		libretro_show_status(3000, fmt::format("Name: {}_   (Up/Down: character, Right: add, Left: remove, Start: accept, Select: cancel)",
			boost::nowide::narrow(s_name_entry.text)));
	}
}

static void libretro_poll_input()
{
	if (!input_poll_cb || !input_state_cb)
		return;

	input_poll_cb();

	s_layout_combo_held_this_frame = false;

	libretro_poll_motion();

	// Raw pad state for the ports that drive something, for the Wii Remotes
	// behind InputManager - and for the GamePad below, which is built from
	// port 0 rather than asking the frontend the same twenty questions a
	// second time.
	for (uint32_t port = 0; port < s_polled_ports; ++port)
	{
		auto& pad = s_port_state[port];
		for (uint32_t id = 0; id < kLibretroJoypadButtons; ++id)
			pad.buttons[id] = id < s_joypad_ids ? input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, id) : 0;

		pad.left_x = input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
		pad.left_y = input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
		pad.right_x = input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X);
		pad.right_y = input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y);
	}

	libretro_poll_remotes(s_polled_ports);
	libretro_nfc_poll();
	libretro_toys_poll();

	auto& state = s_input_state;
	const auto& pad0 = s_port_state[0];

	// Map libretro joypad buttons to Wii U GamePad.
	//
	// One for one, and the reason is worth writing down because the code here
	// used to swap both pairs. The RetroPad is modelled on a SNES controller:
	// libretro.h says B is the south face button, A the east, Y the west and X
	// the north. The Wii U GamePad has exactly that arrangement - A east, B
	// south, X north, Y west - so matching by name and matching by position are
	// the same thing, and nothing needs crossing over. The swap that was here
	// came from the Xbox convention, where the button printed B sits east, and
	// it made the pad answer with the wrong one of each pair: pressing the
	// south button, which is B on a RetroPad and B on a GamePad, arrived in the
	// title as A. Reported from the other end as "b is a ingame".
	state.buttons[VPADController::kButtonId_A] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_A]; // east
	state.buttons[VPADController::kButtonId_B] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_B]; // south
	state.buttons[VPADController::kButtonId_X] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_X]; // north
	state.buttons[VPADController::kButtonId_Y] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_Y]; // west

	state.buttons[VPADController::kButtonId_L] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_L];
	state.buttons[VPADController::kButtonId_R] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_R];
	state.buttons[VPADController::kButtonId_ZL] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_L2];
	state.buttons[VPADController::kButtonId_ZR] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_R2];

	state.buttons[VPADController::kButtonId_Plus] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_START];
	state.buttons[VPADController::kButtonId_Minus] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_SELECT];

	state.buttons[VPADController::kButtonId_Up] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_UP];
	state.buttons[VPADController::kButtonId_Down] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_DOWN];
	state.buttons[VPADController::kButtonId_Left] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_LEFT];
	state.buttons[VPADController::kButtonId_Right] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_RIGHT];

	state.buttons[VPADController::kButtonId_StickL] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_L3];
	state.buttons[VPADController::kButtonId_StickR] = pad0.buttons[RETRO_DEVICE_ID_JOYPAD_R3];
	// HOME (VPAD_HOME), from RetroXR's id 16.
	state.buttons[VPADController::kButtonId_Home] = pad0.buttons[RETROXR_JOYPAD_ID_HOME];
	{
		static bool s_home_was = false;
		const bool home = pad0.buttons[RETROXR_JOYPAD_ID_HOME] != 0;
		if (home != s_home_was)
		{
			s_home_was = home;
			libretro_log(RETRO_LOG_WARN, "[libretro] GamePad HOME %s\n", home ? "pressed" : "released");
		}
	}

	// Analog sticks
	state.left_x = pad0.left_x;
	state.left_y = pad0.left_y;
	state.right_x = pad0.right_x;
	state.right_y = pad0.right_y;

	// The layout shortcut, on the press rather than while it is held. One
	// setting, so at most one of these two is looked at in a frame: disabled
	// reads neither, Tab reads the keyboard and never the pad, a pad
	// combination reads the array that is already in hand and never asks the
	// frontend for a key.
	if (s_next_layout_button == LibretroLayoutButton::KeyTab)
	{
		const bool down = input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_TAB) != 0;
		if (down && !s_next_layout_button_held)
			libretro_next_screen_layout();
		if (down)
			s_layout_combo_held_this_frame = true;
		s_next_layout_button_held = down;
	}
	else if (s_next_layout_button != LibretroLayoutButton::None)
	{
		const auto& pad = s_port_state[0];
		const bool l3 = pad.buttons[RETRO_DEVICE_ID_JOYPAD_L3] != 0;
		const bool r3 = pad.buttons[RETRO_DEVICE_ID_JOYPAD_R3] != 0;
		const bool select = pad.buttons[RETRO_DEVICE_ID_JOYPAD_SELECT] != 0;
		bool down = false;
		switch (s_next_layout_button)
		{
		// Both handled above; named so the switch stays exhaustive.
		case LibretroLayoutButton::None:
		case LibretroLayoutButton::KeyTab: break;
		case LibretroLayoutButton::SelectL3: down = select && l3; break;
		case LibretroLayoutButton::SelectR3: down = select && r3; break;
		case LibretroLayoutButton::AllShoulders:
			down = pad.buttons[RETRO_DEVICE_ID_JOYPAD_L] != 0 &&
				pad.buttons[RETRO_DEVICE_ID_JOYPAD_R] != 0 &&
				pad.buttons[RETRO_DEVICE_ID_JOYPAD_L2] != 0 &&
				pad.buttons[RETRO_DEVICE_ID_JOYPAD_R2] != 0 && l3 && r3;
			break;
		}
		if (down && !s_next_layout_button_held)
			libretro_next_screen_layout();
		if (down)
			s_layout_combo_held_this_frame = true;
		s_next_layout_button_held = down;
	}

	// Any frame the combination is held in is a frame the title does not see. The
	// pad state above is already built, so it is cleared here rather than
	// guarded at every assignment, and the accessors the Wii Remotes read
	// through answer the same way for this frame.
	if (s_layout_combo_held_this_frame)
	{
		std::memset(state.buttons, 0, sizeof(state.buttons));
		state.left_x = 0;
		state.left_y = 0;
		state.right_x = 0;
		state.right_y = 0;
	}

	// Touchscreen (mouse/pointer mapped to GamePad touchscreen)
	state.touch_pressed = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) != 0;
	const int16_t pointerX = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
	const int16_t pointerY = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
	if (state.touch_pressed)
	{
		state.touch_x = pointerX;
		state.touch_y = pointerY;
	}
	libretro_update_cursor(state.touch_pressed, pointerX, pointerY);
}

// Expose input state to the VPAD emulation
// Called from vpad.cpp VPADRead in libretro mode

bool libretro_get_button_state(uint32_t button_id)
{
	if (s_layout_combo_held_this_frame)
		return false;
	if (button_id >= VPADController::kButtonId_Max)
		return false;
	return s_input_state.buttons[button_id] != 0;
}

// Expose the raw per-port state to LibretroController (src/input/api/Libretro)

bool libretro_get_joypad_button(uint32_t port, uint32_t retro_id)
{
	if (s_layout_combo_held_this_frame)
		return false;
	if (port >= kLibretroMaxPorts || retro_id >= kLibretroJoypadButtons)
		return false;
	return s_port_state[port].buttons[retro_id] != 0;
}

void libretro_get_joypad_analog(uint32_t port, float* lx, float* ly, float* rx, float* ry)
{
	if (port >= kLibretroMaxPorts)
	{
		*lx = *ly = *rx = *ry = 0.0f;
		return;
	}

	const auto& pad = s_port_state[port];
	*lx = pad.left_x / 32767.0f;
	*ly = -(pad.left_y / 32767.0f);
	*rx = pad.right_x / 32767.0f;
	*ry = -(pad.right_y / 32767.0f);
}

float libretro_stick_deadzone(uint32_t port)
{
	return s_stick_deadzone[port == 0 ? 0 : 1].load(std::memory_order_relaxed);
}

// The GamePad's sticks reach vpad.cpp straight from here, not through
// ControllerBase like a Pro Controller's or a Wii Remote's (LibretroController
// hands those the same option as their axis setting), so the dead zone is
// applied here, the way ControllerBase does it: scaled radial, the length
// below it is nothing and the rest is stretched to fill 0..1. Without one the
// slightest touch moved the character (demifiend9, Smash 4).
static void libretro_apply_stick_deadzone(float& x, float& y, float deadzone)
{
	const float len = std::sqrt(x * x + y * y);
	if (len <= deadzone)
	{
		x = y = 0.0f;
		return;
	}
	const float scaled = std::min(1.0f, (len - deadzone) / (1.0f - deadzone));
	x = x / len * scaled;
	y = y / len * scaled;
}

void libretro_get_analog_state(float* lx, float* ly, float* rx, float* ry)
{
	*lx = s_input_state.left_x / 32767.0f;
	*ly = -(s_input_state.left_y / 32767.0f);
	*rx = s_input_state.right_x / 32767.0f;
	*ry = -(s_input_state.right_y / 32767.0f);
	const float deadzone = libretro_stick_deadzone(0);
	libretro_apply_stick_deadzone(*lx, *ly, deadzone);
	libretro_apply_stick_deadzone(*rx, *ry, deadzone);
}

bool libretro_get_touch_state(uint16_t* x, uint16_t* y)
{
	if (!s_input_state.touch_pressed)
		return false;
	// Pointer comes in as (-0x7fff..0x7fff) over the libretro presentation
	// surface, which we treat as a 1280x720 (SCREEN_WIDTH x SCREEN_HEIGHT)
	// virtual canvas. In composite DRC modes (SBS / TopBottom / PiP / Both
	// Screens) only the DRC sub-rect is the touchable area; clicks elsewhere
	// don't belong on the GamePad. Map pointer â†’ canvas â†’ DRC sub-rect â†’
	// GamePad touchscreen.
	// The result is in the touch panel's raw units, as VPADController hands
	// them to games (x 92..3975, y 3841..147 from top to bottom): games
	// calibrate tpData themselves, so screen pixels land in one corner.
	const int canvasX = (int)(((int32_t)s_input_state.touch_x + 0x7fff) * (int)libretro_out_width()  / (2 * 0x7fff));
	const int canvasY = (int)(((int32_t)s_input_state.touch_y + 0x7fff) * (int)libretro_out_height() / (2 * 0x7fff));
	int drcX, drcY, drcW, drcH;
	LibretroDRC_ComputeViewport(true, (int)libretro_out_width(), (int)libretro_out_height(), drcX, drcY, drcW, drcH);
	if (drcW <= 0 || drcH <= 0)
		return false;
	if (canvasX < drcX || canvasX >= drcX + drcW || canvasY < drcY || canvasY >= drcY + drcH)
		return false;
	const float nx = (float)(canvasX - drcX) / (float)drcW;
	const float ny = (float)(canvasY - drcY) / (float)drcH;
	*x = (uint16_t)(nx * 3883.0f + 92.0f);
	*y = (uint16_t)(4095.0f - ny * 3694.0f - 254.0f);
	return true;
}

// Where to draw the cursor in an output image of width x height, top-left
// origin, with the size of one cursor pixel. False while it is hidden, or
// when the pointer is not over the GamePad picture.
bool libretro_cursor_position(int width, int height, int& x, int& y, int& scale)
{
	if (!s_cursor_shown.load(std::memory_order_relaxed) || width <= 0 || height <= 0)
		return false;
	if (!LibretroDRC_ShouldRenderScreen(true))
		return false;
	x = (int)((s_cursor_x.load(std::memory_order_relaxed) + 0x7fff) * (int64_t)width  / (2 * 0x7fff));
	y = (int)((s_cursor_y.load(std::memory_order_relaxed) + 0x7fff) * (int64_t)height / (2 * 0x7fff));
	int drcX, drcY, drcW, drcH;
	LibretroDRC_ComputeViewport(true, width, height, drcX, drcY, drcW, drcH);
	if (drcW <= 0 || drcH <= 0 || x < drcX || x >= drcX + drcW || y < drcY || y >= drcY + drcH)
		return false;
	scale = std::max(1, height / 720);
	return true;
}

#ifdef ENABLE_OPENGL
// The OpenGL path: the cursor goes on top of the frame in the frontend's
// framebuffer, one scissored clear per run of same-coloured cursor pixels,
// so nothing is left behind when the same frame is shown again.
static void libretro_draw_cursor_gl(int width, int height)
{
	int cx, cy, scale;
	if (!libretro_cursor_position(width, height, cx, cy, scale))
		return;
	typedef void (*PFNGLSCISSORPROC_)(int, int, int, int);
	typedef void (*PFNGLCLEARCOLORPROC_)(float, float, float, float);
	typedef void (*PFNGLCLEARPROC_)(unsigned int);
	typedef void (*PFNGLCAPPROC_)(unsigned int);
	static PFNGLSCISSORPROC_ _glScissor = nullptr;
	static PFNGLCLEARCOLORPROC_ _glClearColor = nullptr;
	static PFNGLCLEARPROC_ _glClear = nullptr;
	static PFNGLCAPPROC_ _glEnable = nullptr, _glDisable = nullptr;
	if (!_glScissor)
	{
		_glScissor = (PFNGLSCISSORPROC_)cemu_gl_get_proc("glScissor");
		_glClearColor = (PFNGLCLEARCOLORPROC_)cemu_gl_get_proc("glClearColor");
		_glClear = (PFNGLCLEARPROC_)cemu_gl_get_proc("glClear");
		_glEnable = (PFNGLCAPPROC_)cemu_gl_get_proc("glEnable");
		_glDisable = (PFNGLCAPPROC_)cemu_gl_get_proc("glDisable");
	}
	if (!_glScissor || !_glClearColor || !_glClear || !_glEnable || !_glDisable)
		return;
	constexpr unsigned int kScissorTest = 0x0C11, kColorBufferBit = 0x00004000;
	_glEnable(kScissorTest);
	for (int pass = 0; pass < 2; pass++)
	{
		const char want = pass == 0 ? 'B' : 'W';
		const float v = want == 'W' ? 1.0f : 0.0f;
		_glClearColor(v, v, v, 1.0f);
		for (int row = 0; row < g_libretro_cursor_rows; row++)
		{
			const char* line = g_libretro_cursor_shape[row];
			for (int col = 0; line[col]; )
			{
				int run = 1;
				while (line[col + run] == line[col])
					run++;
				if (line[col] == want)
				{
					// Bottom-up, as the frame was blitted.
					const int y0 = cy + row * scale;
					_glScissor(cx + col * scale, height - y0 - scale, run * scale, scale);
					_glClear(kColorBufferBit);
				}
				col += run;
			}
		}
	}
	_glDisable(kScissorTest);
}
#endif

// ============================================================================
// Main run loop
// ============================================================================

#ifdef ENABLE_OPENGL
// The finished frame into the frontend's framebuffer: one blit, on the one
// context there is. The renderer keeps its own idea of what is bound and
// enabled and does not ask GL again, so everything this touches is put back
// the way it found it - otherwise the next draw after this would go into the
// frontend's framebuffer, or be scissored by the cursor's last rectangle.
static void libretro_present_gl()
{
	typedef void (*BindFramebuffer)(unsigned int, unsigned int);
	typedef void (*BlitFramebuffer)(int, int, int, int, int, int, int, int, unsigned int, unsigned int);
	typedef void (*GetIntegerv)(unsigned int, int*);
	typedef void (*GetFloatv)(unsigned int, float*);
	typedef void (*GetBooleani_v)(unsigned int, unsigned int, unsigned char*);
	typedef unsigned char (*IsEnabled)(unsigned int);
	typedef void (*Cap)(unsigned int);
	typedef void (*Scissor)(int, int, int, int);
	typedef void (*ClearColor)(float, float, float, float);
	typedef void (*ColorMaski)(unsigned int, unsigned char, unsigned char, unsigned char, unsigned char);
	static BindFramebuffer bindFramebuffer;
	static BlitFramebuffer blitFramebuffer;
	static GetIntegerv getIntegerv;
	static GetFloatv getFloatv;
	static GetBooleani_v getBooleani_v;
	static IsEnabled isEnabled;
	static Cap enable, disable;
	static Scissor scissor;
	static ClearColor clearColor;
	static ColorMaski colorMaski;
	if (!bindFramebuffer)
	{
		bindFramebuffer = (BindFramebuffer)cemu_gl_get_proc("glBindFramebuffer");
		blitFramebuffer = (BlitFramebuffer)cemu_gl_get_proc("glBlitFramebuffer");
		getIntegerv = (GetIntegerv)cemu_gl_get_proc("glGetIntegerv");
		getFloatv = (GetFloatv)cemu_gl_get_proc("glGetFloatv");
		getBooleani_v = (GetBooleani_v)cemu_gl_get_proc("glGetBooleani_v");
		isEnabled = (IsEnabled)cemu_gl_get_proc("glIsEnabled");
		enable = (Cap)cemu_gl_get_proc("glEnable");
		disable = (Cap)cemu_gl_get_proc("glDisable");
		scissor = (Scissor)cemu_gl_get_proc("glScissor");
		clearColor = (ClearColor)cemu_gl_get_proc("glClearColor");
		colorMaski = (ColorMaski)cemu_gl_get_proc("glColorMaski");
	}
	if (!bindFramebuffer || !blitFramebuffer || !getIntegerv || !getFloatv || !getBooleani_v ||
		!isEnabled || !enable || !disable || !scissor || !clearColor || !colorMaski)
		return;

	constexpr unsigned int kReadFramebuffer = 0x8CA8, kDrawFramebuffer = 0x8CA9;
	constexpr unsigned int kReadFramebufferBinding = 0x8CAA, kDrawFramebufferBinding = 0x8CA6;
	constexpr unsigned int kScissorTest = 0x0C11, kScissorBox = 0x0C10;
	constexpr unsigned int kColorClearValue = 0x0C22, kColorWritemask = 0x0C23;
	constexpr unsigned int kColorBufferBit = 0x00004000, kNearest = 0x2600;

	int readFbo = 0, drawFbo = 0, box[4] = {};
	float clear[4] = {};
	unsigned char mask[4] = {1, 1, 1, 1};
	getIntegerv(kReadFramebufferBinding, &readFbo);
	getIntegerv(kDrawFramebufferBinding, &drawFbo);
	const bool scissorOn = isEnabled(kScissorTest) != 0;
	getIntegerv(kScissorBox, box);
	getFloatv(kColorClearValue, clear);
	getBooleani_v(kColorWritemask, 0, mask);

	const int w = (int)s_gl_frame_width, h = (int)s_gl_frame_height;
	disable(kScissorTest); // a blit is scissored too
	colorMaski(0, 1, 1, 1, 1); // and the cursor's clears are masked
	bindFramebuffer(kReadFramebuffer, s_gl_frame_fbo);
	bindFramebuffer(kDrawFramebuffer, (unsigned int)s_hw_render.get_current_framebuffer());
	// Same orientation on both sides: GL's, bottom up.
	blitFramebuffer(0, 0, w, h, 0, 0, w, h, kColorBufferBit, kNearest);
	libretro_draw_cursor_gl(w, h);

	colorMaski(0, mask[0], mask[1], mask[2], mask[3]);
	clearColor(clear[0], clear[1], clear[2], clear[3]);
	scissor(box[0], box[1], box[2], box[3]);
	if (scissorOn)
		enable(kScissorTest);
	else
		disable(kScissorTest);
	bindFramebuffer(kReadFramebuffer, (unsigned int)readFbo);
	bindFramebuffer(kDrawFramebuffer, (unsigned int)drawFbo);
	s_gl_shown_width = s_gl_frame_width;
	s_gl_shown_height = s_gl_frame_height;
}

// retro_run's wait for a frame, the cothread way: the GPU runs here, on this
// thread, until it finishes a frame or the frame's time is up. When it stops
// for anything else, what it is waiting for comes from the emulated CPU on
// another thread, so this steps aside for that and asks again.
static bool libretro_run_gpu_for_frame(std::chrono::steady_clock::time_point deadline)
{
	while (!s_frame_ready.load(std::memory_order_acquire))
	{
		const LatteGpuYield why = Latte_RunGpu();
		if (s_frame_ready.load(std::memory_order_acquire))
			break;
		// Gone, or held at the pause gate: no frame is coming this run.
		if (why == LatteGpuYield::Finished || why == LatteGpuYield::Parked)
			return false;
		if (std::chrono::steady_clock::now() >= deadline)
			return false;
		std::this_thread::yield();
	}
	return true;
}
#endif // ENABLE_OPENGL

// The end of every retro_run that got as far as a frame: hand the audio over,
// and account for where the frame's time went (cemu_log_audio).
// How long the last hand-over of audio kept retro_run waiting in the
// frontend's audio callback (see the audio grant in retro_run).
static int64_t s_last_audio_wait_us = 0;

// The game's own frame rate, once a second, as a status line on the
// frontend's OSD. RetroArch's FPS counter counts runs, not the title's
// frames: a run that presents the last image again counts there too (NNshi).
static void libretro_report_game_fps(std::chrono::steady_clock::time_point now)
{
	static std::chrono::steady_clock::time_point s_since{};
	static bool s_have_ext = false, s_checked_ext = false;
	static char s_text[64];

	if (!s_show_game_fps || !environ_cb)
	{
		s_since = {};
		s_game_frames.store(0, std::memory_order_relaxed);
		return;
	}
	if (!s_checked_ext)
	{
		unsigned version = 0;
		s_have_ext = environ_cb(RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION, &version) && version >= 1;
		s_checked_ext = true;
	}
	if (s_since == std::chrono::steady_clock::time_point{})
	{
		s_since = now;
		s_game_frames.store(0, std::memory_order_relaxed);
		return;
	}

	const double seconds = std::chrono::duration<double>(now - s_since).count();
	if (seconds < 1.0)
		return;

	const uint32_t frames = s_game_frames.exchange(0, std::memory_order_relaxed);
	s_since = now;
	snprintf(s_text, sizeof(s_text), "Game: %.1f FPS", frames / seconds);

	if (s_have_ext)
	{
		// A status message is the frontend's line for figures like this one,
		// replaced in place rather than stacked up as notifications.
		struct retro_message_ext message = {};
		message.msg = s_text;
		message.duration = 1500;
		message.priority = 1;
		message.level = RETRO_LOG_INFO;
		message.target = RETRO_MESSAGE_TARGET_OSD;
		message.type = RETRO_MESSAGE_TYPE_STATUS;
		message.progress = -1;
		environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &message);
	}
	else
	{
		struct retro_message message{s_text, 90};
		environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
	}
}

// How busy each thread that can hold a frame up was (cemu_log_thread_time):
// CPU time each spent in the last second, against the wall clock. The PPC core
// threads and the GPU thread are read from outside by their handles; they
// live between OSSchedulerBegin/Latte_Start and the stop, which never runs
// during retro_run. s_log_thread_time is declared above libretro_apply_core_options.

namespace coreinit
{
	size_t OSGetSchedulerThreads(std::thread::native_handle_type out[3]);
}
extern std::thread sLatteThread;

#if defined(__linux__)
#include <unistd.h>

// Whether the CPU throttles (sco8487: heat with the charger in): each core's
// clock now, and which core each PPC thread last ran on, from /sys and /proc
namespace coreinit
{
	size_t OSGetSchedulerThreadIds(pid_t out[3]);
}

static long libretro_read_long(const std::string& path)
{
	long value = -1;
	if (FILE* file = fopen(path.c_str(), "r"))
	{
		if (fscanf(file, "%ld", &value) != 1)
			value = -1;
		fclose(file);
	}
	return value;
}

// Field 39 of /proc/self/task/<tid>/stat: the CPU it last ran on
static int libretro_thread_last_cpu(pid_t tid)
{
	FILE* file = fopen(fmt::format("/proc/self/task/{}/stat", tid).c_str(), "r");
	if (!file)
		return -1;
	char buf[1024];
	const size_t n = fread(buf, 1, sizeof(buf) - 1, file);
	fclose(file);
	buf[n] = 0;
	const char* p = strrchr(buf, ')');
	if (!p)
		return -1;
	// After the name come fields 3 on; the CPU is the 37th of them
	int field = 2;
	for (; *p && field < 39; p++)
		if (*p == ' ')
			field++;
	return field == 39 ? atoi(p) : -1;
}

static std::string libretro_cpu_clocks()
{
	std::string line = "cpu MHz now:";
	const long count = sysconf(_SC_NPROCESSORS_CONF);
	for (long i = 0; i < count; i++)
	{
		const long cur = libretro_read_long(fmt::format("/sys/devices/system/cpu/cpu{}/cpufreq/scaling_cur_freq", i));
		const long max = libretro_read_long(fmt::format("/sys/devices/system/cpu/cpu{}/cpufreq/cpuinfo_max_freq", i));
		if (cur < 0)
			line += fmt::format(" {}:?", i);
		else if (max > 0)
			line += fmt::format(" {}:{}/{}", i, cur / 1000, max / 1000);
		else
			line += fmt::format(" {}:{}", i, cur / 1000);
	}
	line += "; PPC cores last ran on cpu";
	pid_t ids[3];
	const size_t idCount = coreinit::OSGetSchedulerThreadIds(ids);
	for (size_t i = 0; i < idCount; i++)
		line += fmt::format("{}{}", i ? ", " : " ", libretro_thread_last_cpu(ids[i]));
	return line;
}
#endif

static int64_t libretro_thread_cpu_us(std::thread::native_handle_type h)
{
	// No thread: a GPU on a cothread has none of its own (Latte.h)
	if (h == std::thread::native_handle_type{})
		return -1;
#if BOOST_OS_WINDOWS
	// MSVC's std::thread handle is the thread's HANDLE; MinGW's (winpthreads)
	// is a pthread_t, whose HANDLE winpthreads gives
#if defined(__MINGW32__)
	const HANDLE thread = pthread_gethandle(h);
#else
	const HANDLE thread = (HANDLE)h;
#endif
	FILETIME created, exited, kernel, user;
	if (!GetThreadTimes(thread, &created, &exited, &kernel, &user))
		return -1;
	auto ticks = [](const FILETIME& f) { return ((int64_t)f.dwHighDateTime << 32) | f.dwLowDateTime; };
	return (ticks(kernel) + ticks(user)) / 10;
#elif BOOST_OS_MACOS || BOOST_OS_IOS
	// Apple has no pthread_getcpuclockid
	thread_basic_info_data_t info;
	mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
	if (thread_info(pthread_mach_thread_np(h), THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS)
		return -1;
	return (int64_t)(info.user_time.seconds + info.system_time.seconds) * 1000000 +
		info.user_time.microseconds + info.system_time.microseconds;
#else
	clockid_t clock;
	struct timespec ts;
	if (pthread_getcpuclockid(h, &clock) != 0 || clock_gettime(clock, &ts) != 0)
		return -1;
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
#endif
}

// the line a second of libretro_log_thread_time (a diagnostic option),
// made as strings
static void libretro_write_thread_time(const int64_t* cpu, const int64_t* last, size_t cores, int64_t wall)
{
	auto busy = [&](size_t i) -> std::string {
		if (cpu[i] < 0 || last[i] < 0)
			return "?";
		return fmt::format("{}%", (cpu[i] - last[i]) * 100 / wall);
	};
	std::string line = "threads, % of one host core:";
	for (size_t i = 0; i < cores; i++)
		line += fmt::format(" PPC core {} {},", i, busy(i));
	if (Latte_IsGpuCothread())
		line += fmt::format(" frontend with the GPU {}", busy(cores + 1));
	else
		line += fmt::format(" GPU {}, frontend {}", busy(cores), busy(cores + 1));
	cemuLog_log(LogType::Force, "{}", line);
#if defined(__linux__)
	cemuLog_log(LogType::Force, "{}", libretro_cpu_clocks());
#endif
}

static void libretro_log_thread_time(std::chrono::steady_clock::time_point now)
{
	// every frame while the option is on: nothing allocated until the line
	// a second is written
	static std::chrono::steady_clock::time_point s_since{};
	static int64_t s_last[5];
	static size_t s_lastCount = 0;
	if (!s_log_thread_time || !s_game_loaded)
	{
		s_since = {};
		return;
	}

	std::thread::native_handle_type threads[5];
	const size_t cores = coreinit::OSGetSchedulerThreads(threads);
	size_t count = cores;
	threads[count++] = sLatteThread.native_handle();
#if BOOST_OS_WINDOWS && !defined(__MINGW32__)
	threads[count++] = GetCurrentThread();
#else
	threads[count++] = pthread_self();
#endif
	int64_t cpu[5];
	for (size_t i = 0; i < count; i++)
		cpu[i] = libretro_thread_cpu_us(threads[i]);

	if (s_since == std::chrono::steady_clock::time_point{} || s_lastCount != count)
	{
		s_since = now;
		memcpy(s_last, cpu, sizeof(cpu));
		s_lastCount = count;
		return;
	}
	const int64_t wall = std::chrono::duration_cast<std::chrono::microseconds>(now - s_since).count();
	if (wall < 1000000)
		return;

	libretro_write_thread_time(cpu, s_last, cores, wall);
	s_since = now;
	memcpy(s_last, cpu, sizeof(cpu));
}

static void libretro_finish_run(std::chrono::steady_clock::time_point start,
	std::chrono::steady_clock::time_point waited, bool timedOut)
{
	using prof_clock = std::chrono::steady_clock;
	const auto presented = prof_clock::now();
	libretro_report_game_fps(presented);
	libretro_log_thread_time(presented);

	// Rendering ahead: the frame is handed over, so the next one may start
	// now, while the frontend presents this one and waits for the vsync, and
	// not only when the next retro_run comes. That gives it the whole frame
	// interval instead of the most of a frame retro_run waits, at the cost of
	// one frame of latency - what standalone Cemu's swapchain does anyway.
	if (s_render_ahead)
		libretro_frame_gate_grant();

	// With Audio Thread on, RetroArch pulls the audio itself
	if (!LibretroAudioAPI::IsThreadMode())
		LibretroAudioAPI::FlushAudio((size_t)(48000.0 / s_output_fps));
	s_last_audio_wait_us = std::chrono::duration_cast<std::chrono::microseconds>(prof_clock::now() - presented).count();

	if (LibretroAudioAPI::IsStatsLogging())
	{
		static auto s_since = start;
		static auto s_last_end = start;
		static uint64_t s_runs = 0, s_timeouts = 0;
		static int64_t s_wait_us = 0, s_present_us = 0, s_audio_us = 0, s_outside_us = 0;
		const auto end = prof_clock::now();
		auto us = [](auto d) { return (int64_t)std::chrono::duration_cast<std::chrono::microseconds>(d).count(); };
		s_runs++;
		s_timeouts += timedOut ? 1 : 0;
		s_wait_us += us(waited - start);
		s_present_us += us(presented - waited);
		s_audio_us += us(end - presented);
		s_outside_us += us(start - s_last_end);
		s_last_end = end;
		if (end - s_since >= std::chrono::seconds(1))
		{
			cemuLog_log(LogType::Force,
				"frame: {} retro_run ({} timed out waiting for the GPU), {} frames ready; ms in retro_run: "
				"wait {}, present {}, audio {}; ms outside retro_run {}; GPU thread waited at the gate {} ms",
				s_runs, s_timeouts, s_prof_frames_ready.exchange(0),
				s_wait_us / 1000, s_present_us / 1000, s_audio_us / 1000, s_outside_us / 1000,
				s_prof_gate_wait_us.exchange(0) / 1000);
			s_since = end;
			s_runs = s_timeouts = 0;
			s_wait_us = s_present_us = s_audio_us = s_outside_us = 0;
		}
	}
}

// A WUA conversion's progress, while one runs (on its own thread): shown
// and logged from here, the only place the core can say anything; strings
// made as it goes, outside the frames of a game
static void libretro_show_conversion_progress()
{
	// The conversion runs on its own thread; this is the only place the
	// core can say anything to the user, so it repeats where it has got to
	// rather than leaving them looking at a black screen for minutes.
	static std::string s_shown;
	static int s_shown_progress = -2;
	static bool s_logged_this = false;
	std::string text;
	int progress = -1;
	{
		const auto status = s_convert_status.Read();
		text = status->text;
		progress = status->progress;
	}
	if (!text.empty() && environ_cb)
	{
		// A progress message rather than a notification, and sent every
		// frame rather than every sixtieth: a notification is a toast with
		// a lifetime, so it came and went and hid behind an open menu,
		// while a progress message is a bar the frontend keeps on screen
		// and updates in place until the figure reaches 100.
		unsigned version = 0;
		const bool have_ext = environ_cb(RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION, &version) && version >= 1;
		if (have_ext)
		{
			s_shown = text;
			struct retro_message_ext message = {};
			message.msg = s_shown.c_str();
			message.duration = 4000;
			message.priority = 3;
			message.level = RETRO_LOG_INFO;
			message.target = RETRO_MESSAGE_TARGET_OSD;
			message.type = RETRO_MESSAGE_TYPE_PROGRESS;
			message.progress = (int8_t)((progress < 0) ? -1 : (progress > 100 ? 100 : progress));
			environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &message);
		}
		else if (text != s_shown)
		{
			// No message interface: the old call is all there is, and it
			// takes a frame count rather than a bar, so it stays throttled
			// to when the text actually changes.
			s_shown = text;
			struct retro_message message{s_shown.c_str(), 240};
			environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
		}

		// Also in the frontend's log, once per distinct message: the OSD is
		// gone in seconds, and this is the only record of a conversion that
		// went wrong.
		if (progress != s_shown_progress || !s_logged_this)
		{
			if (progress < 0 || progress / 10 != s_shown_progress / 10)
			{
				libretro_log(RETRO_LOG_INFO, "%s\n", text.c_str());
				s_logged_this = true;
			}
			s_shown_progress = progress;
		}
	}

	// Finished, one way or the other. The title never stopped, so there is
	// nothing to close and nothing to return to: the conversion simply
	// stops being in progress, the submenu comes back, and the last message
	// stays up its own few seconds.
	if (s_convert_finished.load())
	{
		if (s_convert_thread.joinable())
			s_convert_thread.join();
		s_convert_mode.store(false);
		s_convert_finished = false;
		libretro_update_convert_visibility();
		if (s_install_switch_on)
		{
			s_install_switch_on = false;
			libretro_set_option_value("cemu_install_titles", "disabled");
		}
		if (s_install_game_switch_on)
		{
			s_install_game_switch_on = false;
			libretro_set_option_value("cemu_install_game", "disabled");
		}
	}
}

RETRO_API void retro_run()
{
	// an H.264 decoder the GPU was behind on tries again
	H264::FrameTick();
	// Cemu's notifications, the error viewer's text among them, from whatever
	// thread they came from, to the frontend's messages here on its own
	LatteOverlay_takeNotifications([](const char* text, sint32 durationMs) {
		libretro_show_message(RETRO_LOG_INFO, (unsigned)std::max<sint32>(durationMs, 1000), text);
	});

	if (s_ppc_process_exited.exchange(false, std::memory_order_acq_rel) && environ_cb)
	{
		cemuLog_log(LogType::Force, "[Libretro] emulated process exited, asking the frontend to shut down");
		// Nothing more into the frontend's audio driver from here on. This is
		// the one close the core starts itself, so it is the one close where
		// there is a "before" to stop in - a close the user asks for arrives as
		// retro_unload_game with no warning ahead of it. The title has exited
		// either way, so what is left in the ring is a title's worth of nothing.
		s_audio_submission_allowed = false;
		environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
	}

	if (s_convert_mode.load())
		libretro_show_conversion_progress();

	// The startup handshake, and the reason most of the startup machinery that
	// used to be here is gone. The title starts on this thread, in this call,
	// and this call does not return until it is running or has failed. While
	// the core is inside retro_run the frontend cannot close the content, so
	// the window a launch on its own thread had to be guarded against - a close
	// arriving mid-launch, a renderer released from under Latte_Start, a GPU
	// thread entering on a context that is already gone - does not exist.
	//
	// The cost is the frontend's menu waiting for the load, which is what it is
	// waiting for anyway.
	if (s_reset_requested.exchange(false, std::memory_order_acq_rel) && s_game_loaded)
	{
		// Both halves here, on this thread, one after the other. CemuCommonInit
		// is deliberately not repeated - it sets up the emulated machine, not
		// the title, and it has already run - so the start is the title half of
		// the launch only. The renderer went down with the title:
		// LatteThread_Exit deletes it and releases g_renderer, and the Latte
		// thread this starts dereferences that pointer before anything else it
		// does.
		//
		// Options changed in the menu are read first. The menu stops retro_run,
		// so a change made there and the reset that follows it reach this run
		// together, and the check further down came too late for the start
		// below: it ran with the old account (Shoegzer), and anything else
		// that applies at a start.
		bool options_updated = false;
		if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &options_updated) && options_updated)
		{
			libretro_apply_core_options();
			libretro_update_output_fps();
		}
		// a title launch asked for before the reset goes with it
		s_title_launch_requested.store(0, std::memory_order_release);
		if (libretro_reset_stop_title())
		{
			libretro_create_renderer();
			libretro_setup_graphic_packs(); // pack options changed since are taken now
			libretro_prepare_and_launch_title();
			libretro_toys_publish(); // a base switched on or off is the new start's
		}
		video_cb(NULL, libretro_out_width(), libretro_out_height(), 0);
		return;
	}

	// The emulated process asked for another title: the same two halves as a
	// reset, here, with that title in place of the content's own. Upstream
	// did both on a detached thread of their own, beside whatever the
	// frontend's thread was doing - a close among them - and under OpenGL
	// with no way to run the GPU, which is this thread's to run.
	if (const uint64 launchTitleId = s_title_launch_requested.exchange(0, std::memory_order_acq_rel);
		launchTitleId && s_game_loaded)
	{
		cemuLog_log(LogType::Force, "[libretro] the title asked for title {:016x}: stopping it and starting that", launchTitleId);
		if (libretro_reset_stop_title())
		{
			libretro_create_renderer();
			libretro_setup_graphic_packs();
			libretro_prepare_and_launch_title(launchTitleId);
			if (!s_game_loaded)
			{
				libretro_show_message(RETRO_LOG_ERROR, 6000,
					"The title asked for another title, which could not be started");
				if (environ_cb)
					environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
			}
		}
		video_cb(NULL, libretro_out_width(), libretro_out_height(), 0);
		return;
	}

	if (!s_game_loaded && !s_launch_attempted && !s_game_path.empty() &&
		(!s_use_hw_render || s_hw_render_initialized))
	{
		s_launch_attempted = true;
		if (s_use_hw_render && !g_renderer)
		{
			// context_reset ran and left no renderer behind. There is nothing to
			// start a GPU thread on, and every later symptom of carrying on -
			// the null dereference inside the driver, the black screen - is
			// worse than saying so here.
			cemuLog_log(LogType::Force, "[libretro] the frontend's context produced no renderer - not launching");
			libretro_log(RETRO_LOG_ERROR, "could not create a renderer on the frontend's graphics context\n");
			if (environ_cb)
				environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
			video_cb(NULL, libretro_out_width(), libretro_out_height(), 0);
			return;
		}
		try
		{
			libretro_launch_game();
		}
		catch (const std::exception& ex)
		{
			cemuLog_log(LogType::Force, "[libretro] the launch ended with an exception: {}", ex.what());
			libretro_log(RETRO_LOG_ERROR, "could not launch the title: %s\n", ex.what());
		}
		catch (...)
		{
			cemuLog_log(LogType::Force, "[libretro] the launch ended with an exception of unknown type");
			libretro_log(RETRO_LOG_ERROR, "could not launch the title\n");
		}
		if (!s_game_loaded && !s_install_content)
		{
			// The launch is not retried: whatever stopped it - a missing key, a
			// title that would not prepare - is still true next frame, and a
			// core that keeps trying says nothing about why.
			if (environ_cb)
				environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
		}
		// The title's graphic packs are active now, and one may set a frame rate
		if (s_game_loaded)
			libretro_update_output_fps();
		// The first frame belongs to the title, not to the load that just ran.
		video_cb(NULL, libretro_out_width(), libretro_out_height(), 0);
		return;
	}

	if (!s_game_loaded)
	{
		video_cb(NULL, libretro_out_width(), libretro_out_height(), 0);
		return;
	}

	// Check if core options changed
	bool options_updated = false;
	if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &options_updated) && options_updated)
	{
		libretro_apply_core_options();
		libretro_update_output_fps();
	}

	// The title's swap interval
	libretro_update_output_fps(true);

	// Poll input
	libretro_poll_input();
	libretro_update_name_entry();
	// The emulated controllers, now that the frontend's input is read: what
	// upstream's input thread did every millisecond (InputManager)
	InputManager::instance().update_controllers();
	libretro_update_rumble();
	// what the frontend's microphone captured this frame, for the title's
	libretro_mic_run(s_output_fps);
	libretro_update_software_keyboard();
	// Before the GPU thread is let go: the frontend's views decide the layout
	// the next frame is drawn with
	libretro_update_video_views_status();

	using prof_clock = std::chrono::steady_clock;
	const auto profStart = prof_clock::now();
	bool profTimedOut = false;

	// Ask for a frame: the GPU thread is parked at the gate after the last swap.
	// Rendering ahead, it was asked at the end of the last retro_run instead.
	if (!s_render_ahead)
		libretro_frame_gate_grant();
	// The grant is also the frame's audio: AX makes a frame every 3 ms of the
	// guest's time (ax_out.cpp), which the grant moves a frame on - 800
	// samples at 60 Hz, as any core hands over, at whatever speed the
	// frontend calls.

	// Wait for the frame from the GPU thread, at most one frame time at the
	// rate reported - which follows the title's swap interval, so a 30 fps
	// title gets 33 ms. A frame not there by then shows up in the next
	// retro_run, and this one presents the last image again. The whole frame
	// time, as standalone gives it (NNshi); waiting 72 % of it (the old fixed
	// 12 ms at 60 Hz) measured no faster on a PC or a phone.
	{
		const auto frameTime = std::chrono::microseconds((int64_t)(1000000.0 / s_output_fps));
#ifdef ENABLE_OPENGL
		if (Latte_IsGpuCothread())
		{
			profTimedOut = !libretro_run_gpu_for_frame(prof_clock::now() + frameTime);
			s_frame_ready = false;
		}
		else
#endif
		{
			// Until the frame is ready or its time is up, parked on the
			// eventcount the GPU thread notifies after setting the flag
			const auto deadline = std::chrono::steady_clock::now() + frameTime;
			profTimedOut = false;
			while (!s_frame_ready.load(std::memory_order_acquire))
			{
				const int64_t left = std::chrono::duration_cast<std::chrono::microseconds>(
					deadline - std::chrono::steady_clock::now()).count();
				if (left <= 0)
				{
					profTimedOut = true;
					break;
				}
				const int key = retro_eventcount_prepare_wait(&s_frame_wake);
				if (s_frame_ready.load(std::memory_order_acquire))
				{
					retro_eventcount_cancel_wait(&s_frame_wake);
					break;
				}
				retro_eventcount_commit_wait_timeout(&s_frame_wake, key, left);
			}
			s_frame_ready = false;
		}
	}
	const auto profWaited = prof_clock::now();

#ifdef ENABLE_VULKAN
	// Vulkan: present via HW render interface
	if (s_graphics_api == SelectedGraphicsAPI::Vulkan)
	{
		if (s_vk_interface)
		{
			// RetroArch rebuilds its video driver behind the core's back (a
			// fullscreen toggle does exactly that) and frees the interface it
			// handed over, without calling context_destroy or context_reset. Ask
			// for the current one every frame instead of presenting through the
			// pointer cached when the renderer was created.
			{
				const struct retro_hw_render_interface* cur_iface = nullptr;
				if (environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &cur_iface) && cur_iface &&
					cur_iface->interface_type == RETRO_HW_RENDER_INTERFACE_VULKAN)
				{
					s_vk_interface = (const struct retro_hw_render_interface_vulkan*)cur_iface;
					LibretroVkQueue::SetInterface(s_vk_interface);
				}
				else
				{
					s_vk_interface = nullptr;
					LibretroVkQueue::SetInterface(nullptr);
				}
			}

			auto* vkRenderer = VulkanRenderer::GetInstance();
			// Nothing drawn into it yet: its memory is whatever the driver had,
			// and handing that over is the band of corrupt pixels that showed
			// after a reset until the title drew its first frame. A fresh start
			// never showed it only because the frontend gets null frames until
			// the title is loaded, and a reset skips that window.
			if (vkRenderer && !vkRenderer->m_presentImageHasContent)
			{
				video_cb(NULL, libretro_out_width(), libretro_out_height(), 0);
				libretro_finish_run(profStart, profWaited, profTimedOut);
				return;
			}
			if (vkRenderer && vkRenderer->m_presentImageView && s_vk_interface && s_vk_interface->set_image)
			{
				// Set the presentation image for RetroArch to display
				s_vk_present_image.image_view = vkRenderer->m_presentImageView;
				s_vk_present_image.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				s_vk_present_image.create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
				s_vk_present_image.create_info.image = vkRenderer->m_presentImage;
				s_vk_present_image.create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
				s_vk_present_image.create_info.format = VK_FORMAT_R8G8B8A8_UNORM;
				s_vk_present_image.create_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

				s_vk_interface->set_image(s_vk_interface->handle, &s_vk_present_image,
					0, nullptr, VK_QUEUE_FAMILY_IGNORED);
			}
		}
		libretro_report_out_size();
		libretro_send_video_views(libretro_out_width(), libretro_out_height());
		video_cb(RETRO_HW_FRAME_BUFFER_VALID, libretro_out_width(), libretro_out_height(), 0);
		libretro_finish_run(profStart, profWaited, profTimedOut);
		return;
	}
#endif

	// OpenGL: the finished frame is still in the backbuffer it was drawn into,
	// on this same context - one blit into the frontend's framebuffer.
#ifdef ENABLE_OPENGL
	if (s_gl_frame_fbo)
		libretro_present_gl();
#endif // ENABLE_OPENGL

	libretro_report_out_size();
	libretro_send_video_views(libretro_out_width(), libretro_out_height());
	video_cb(RETRO_HW_FRAME_BUFFER_VALID, libretro_out_width(), libretro_out_height(), 0);
	// Flush audio
	libretro_finish_run(profStart, profWaited, profTimedOut);
}

// ============================================================================
// Save states (not supported yet)
// ============================================================================

RETRO_API size_t retro_serialize_size()
{
	return 0; // Save states not supported
}

RETRO_API bool retro_serialize(void* data, size_t size)
{
	return false;
}

RETRO_API bool retro_unserialize(const void* data, size_t size)
{
	return false;
}

// ============================================================================
// Memory maps, for the frontend's cheat search and memory viewer
// ============================================================================

// Cemu keeps the whole PowerPC address space in one host allocation, so a
// window into it is a pointer and a length: memory_base plus the guest address.
// The ranges are described rather than the whole 4 GiB, because a search over
// space that was never mapped is both slow and full of false hits. The
// addresses the frontend then shows are Wii U effective addresses, which is
// what published codes use, and they are stable across runs.
//
// The pointers are only good while a title is mounted, so the map is registered
// after the title launches and cleared when it shuts down.
static std::vector<retro_memory_descriptor> s_memory_descriptors;

static void libretro_add_memory_range(const MMURange& range, const char* name)
{
	if (!range.isMapped())
		return;

	retro_memory_descriptor desc{};
	desc.flags = RETRO_MEMDESC_BIGENDIAN | RETRO_MEMDESC_SYSTEM_RAM; // Espresso is big-endian
	desc.ptr = range.getPtr();
	desc.offset = 0;
	desc.start = range.getBase();
	desc.len = range.getSize();
	desc.addrspace = name;
	s_memory_descriptors.push_back(desc);
}

static void libretro_publish_memory_maps()
{
	s_memory_descriptors.clear();
	if (!memory_base)
		return;

	libretro_add_memory_range(mmuRange_MEM2, "MEM2");
	libretro_add_memory_range(mmuRange_MEM1, "MEM1");
	libretro_add_memory_range(mmuRange_FGBUCKET, "FGBUCKET");

	if (s_memory_descriptors.empty())
		return;

	retro_memory_map map{};
	map.descriptors = s_memory_descriptors.data();
	map.num_descriptors = static_cast<unsigned>(s_memory_descriptors.size());
	if (!environ_cb(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &map))
	{
		libretro_log(RETRO_LOG_INFO, "frontend took no memory maps\n");
		s_memory_descriptors.clear();
		return;
	}

	for (const retro_memory_descriptor& desc : s_memory_descriptors)
		libretro_log(RETRO_LOG_INFO, "memory map: %s at 0x%08X, %u KB\n",
			desc.addrspace, static_cast<unsigned>(desc.start),
			static_cast<unsigned>(desc.len / 1024));
}

static void libretro_clear_memory_maps()
{
	if (s_memory_descriptors.empty())
		return;

	// Hand the frontend an empty map rather than leaving it holding pointers
	// into memory that shutdown is about to unmap.
	retro_memory_map map{};
	environ_cb(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &map);
	s_memory_descriptors.clear();
}

// ============================================================================
// Cheats (not supported)
// ============================================================================

RETRO_API void retro_cheat_reset() {}
RETRO_API void retro_cheat_set(unsigned index, bool enabled, const char* code) {}

// ============================================================================
// Memory access
// ============================================================================

RETRO_API unsigned retro_get_region()
{
	return RETRO_REGION_NTSC;
}

RETRO_API void* retro_get_memory_data(unsigned id)
{
	return nullptr;
}

RETRO_API size_t retro_get_memory_size(unsigned id)
{
	return 0;
}
