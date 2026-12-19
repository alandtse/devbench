#include "Tools_Fallout4.h"

#include "core/GameState.h"
#include "core/KeyboardHost.h"
#include "core/MainThread.h"
#include "core/MainThreadTask.h"
#include "core/ToolRegistry.h"

#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// The keyboard seam on Fallout 4, flat and VR: keys and mouse buttons go into the game's BSInputEventQueue from
// devbench's main-thread drain (after OnIdle's frame call, see MainThread.cpp). Every input receiver takes the events
// newer than the last one it handled, so an event queued there reaches them all on their next pass. A held key is
// queued again each frame, as the real keyboard device does while a key stays down.
namespace
{
	using namespace std::chrono;

	struct RepeatingKey
	{
		std::uint16_t scancode;
		std::uint64_t generation;
		std::int64_t  pressedAtGameMs;
		std::int64_t  expiresAtMs;
		bool          fresh;  ///< pressed since the last repeat pass, which skips it once
	};

	// Main thread only.
	std::vector<RepeatingKey> g_repeating;
	bool                      g_repeatScheduled = false;

	std::atomic<std::uint64_t> g_repeatCutoff{ 0 };

	std::int64_t NowMs()
	{
		return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
	}

	RE::INPUT_DEVICE DeviceOf(std::uint16_t a_code)
	{
		return dvb::EngineButtonOf(a_code).device == dvb::EngineDevice::kMouse ? RE::INPUT_DEVICE::kMouse : RE::INPUT_DEVICE::kKeyboard;
	}

	void AddButton(RE::BSInputEventQueue& a_queue, std::uint16_t a_code, float a_value, float a_heldSecs)
	{
		a_queue.AddButtonEvent(DeviceOf(a_code), 0, dvb::kbhost::EngineId(a_code), a_value, a_heldSecs);
	}

	/**
	 * The game's window, or null. Main::hwnd is read at CommonLibF4's flat offset, so it counts only when it is a window
	 * of this process.
	 */
	HWND GameWindow()
	{
		const auto* main = RE::Main::GetSingleton();
		if (!main)
			return nullptr;
		const auto window = reinterpret_cast<HWND>(main->hwnd);
		DWORD      process = 0;
		if (!::IsWindow(window) || !::GetWindowThreadProcessId(window, &process) || process != ::GetCurrentProcessId())
			return nullptr;
		return window;
	}

	/**
	 * Posts a keyboard key's WM_KEYDOWN or WM_KEYUP to the game's window, as a real key press sends besides the raw input
	 * the game's keyboard device reads: an ImGui text field (Mods Config's) takes its keys from the window, and the
	 * message loop's TranslateMessage turns a down into the key's character. Modifiers go as the generic VK_SHIFT /
	 * VK_CONTROL / VK_MENU, as Windows sends them; a posted modifier does not change GetKeyState, so a chord does not
	 * reach ImGui as one.
	 */
	void PostKeyMessage(std::uint16_t a_code, bool a_down)
	{
		if (DeviceOf(a_code) != RE::INPUT_DEVICE::kKeyboard)
			return;
		const auto window = GameWindow();
		if (!window)
			return;
		auto vk = static_cast<WPARAM>(dvb::kbhost::EngineId(a_code));
		switch (vk) {
		case VK_LSHIFT:
		case VK_RSHIFT:
			vk = VK_SHIFT;
			break;
		case VK_LCONTROL:
		case VK_RCONTROL:
			vk = VK_CONTROL;
			break;
		case VK_LMENU:
		case VK_RMENU:
			vk = VK_MENU;
			break;
		default:
			break;
		}
		// repeat count 1, the scan code, the extended-key bit; a release also sets the previous-state and transition bits
		LPARAM lparam = 1 | (static_cast<LPARAM>(a_code & 0x7F) << 16) | ((a_code & 0x80) ? (LPARAM{ 1 } << 24) : 0);
		if (!a_down)
			lparam |= (LPARAM{ 1 } << 30) | (LPARAM{ 1 } << 31);
		::PostMessageW(window, a_down ? WM_KEYDOWN : WM_KEYUP, vk, lparam);
	}

	void ScheduleRepeat();

	/**
	 * Queues every held key again with its time held, once a frame while any is held. A key pressed since the last
	 * pass is skipped once, so its press is not followed by a repeat in the same frame; a key whose lease ran out
	 * waits for the core's watchdog to release it.
	 */
	void RepeatPass()
	{
		g_repeatScheduled = false;
		const auto cutoff = g_repeatCutoff.load(std::memory_order_acquire);
		std::erase_if(g_repeating, [=](const RepeatingKey& a_key) { return a_key.generation <= cutoff; });
		if (g_repeating.empty())
			return;
		if (auto* queue = RE::BSInputEventQueue::GetSingleton()) {
			const auto now = NowMs();
			const auto gameNow = dvb::kbhost::GameNowMs();
			for (auto& key : g_repeating) {
				if (key.fresh) {
					key.fresh = false;
					continue;
				}
				if (now < key.expiresAtMs)
					AddButton(*queue, key.scancode, 1.0F, dvb::HeldDownSeconds(key.pressedAtGameMs, gameNow));
			}
		}
		ScheduleRepeat();
	}

	// A task the drain runs queues another for the next frame, so this runs once a frame.
	void ScheduleRepeat()
	{
		if (g_repeatScheduled)
			return;
		g_repeatScheduled = dvb::MainThread::Post(&RepeatPass);
	}

	/**
	 * Runs a_fn in devbench's main-thread drain and waits up to 5 s for it to start; a task that has not started by
	 * then is abandoned and throws, one that started is left to finish and its future returned.
	 */
	std::future<dvb::json> RunInDrain(std::function<dvb::json()> a_fn)
	{
		const auto deadline = steady_clock::now() + seconds(5);
		auto       invocation = std::make_shared<dvb::MainThread::QueuedTask>(std::move(a_fn), deadline);
		auto       future = invocation->GetFuture();
		if (!dvb::MainThread::Post([invocation] { invocation->Run(); }))
			throw dvb::ToolError(503, "devbench's main-thread queue is unavailable");
		if (future.wait_until(deadline) == std::future_status::ready)
			return future;
		if (invocation->Abandon())
			throw dvb::MainThread::TaskTimeout(false, "the main thread did not take the key within 5000ms; the key was not queued");
		return future;
	}
}

namespace dvb::kbhost
{
	// Only devbench's own drain is on the main thread: F4SE's AddTask runs tasks on worker threads.
	bool Ready() { return MainThread::ConfinedToMainThread(); }

	const char* NotReadyReason()
	{
		return "keyboard input needs devbench's main-thread drain, which this runtime does not have (see the log)";
	}

	const char* Injection() { return "Fallout4.BSInputEventQueue"; }

	/**
	 * Fallout's keyboard device reports Windows virtual keys, and its control map is keyed by them (Tab 0x09, W 0x57,
	 * leftShift 0xA0), so a catalog key goes in as its US-layout virtual key; a raw scan code the catalog does not
	 * name takes the current layout's. Mouse buttons are 0, 1 and 2, as the catalog numbers them.
	 */
	std::int32_t EngineId(std::uint16_t a_code)
	{
		const auto engine = EngineButtonOf(a_code);
		if (engine.device == EngineDevice::kMouse)
			return engine.id;
		if (const auto vk = VirtualKeyOf(a_code))
			return *vk;
		const UINT scan = (a_code & 0x80) ? (0xE000 | (a_code & 0x7F)) : a_code;
		return static_cast<std::int32_t>(::MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX));
	}

	std::future<json> QueueButton(const KeyboardLease& a_lease, bool a_down, float a_heldSecs)
	{
		// mouse buttons number from 0; a keyboard key with no virtual key would press nothing
		const auto scancode = a_lease.key.scancode;
		if (a_down && EngineButtonOf(scancode).device != EngineDevice::kMouse && EngineId(scancode) == 0)
			throw ToolError(400, std::format("key '{}' has no virtual key on this keyboard layout", a_lease.key.name));
		return RunInDrain([=]() -> json {
			if (a_down && a_lease.generation <= g_repeatCutoff.load(std::memory_order_acquire))
				throw ToolError(503, "keyboard press cancelled by game load");
			auto* queue = RE::BSInputEventQueue::GetSingleton();
			if (!queue)
				throw ToolError(503, "Fallout 4's input event queue is not created yet");
			const auto code = a_lease.key.scancode;
			std::erase_if(g_repeating, [=](const RepeatingKey& a_key) { return a_key.scancode == code; });
			if (a_down) {
				g_repeating.push_back({ code, a_lease.generation, a_lease.pressedAtGameMs, a_lease.expiresAtMs, true });
				ScheduleRepeat();
			}
			AddButton(*queue, code, a_down ? 1.0F : 0.0F, a_down ? 0.0F : a_heldSecs);
			PostKeyMessage(code, a_down);
			return json{ { "frame", game::CurrentFrame() } };
		});
	}

	void CutRepeats(std::uint64_t a_generation) noexcept { g_repeatCutoff.store(a_generation, std::memory_order_release); }

	// Fallout has no game clock of devbench's yet: a hold is measured on the wall clock, so a changed time scale does
	// not stretch it as it does on Skyrim.
	std::int64_t GameNowMs() { return NowMs(); }

	bool SleepGameMs(int a_gameMs)
	{
		std::this_thread::sleep_for(milliseconds(a_gameMs));
		return true;
	}
}

namespace dvb
{
	/**
	 * Posts UTF-8 text to the game's window as one WM_CHAR per UTF-16 unit, as typing it would: an ImGui text field takes
	 * it through its window hook, and the game's window procedure queues it as character events (the console). The game's
	 * message loop reads in the system's code page, so a character outside it arrives as '?'.
	 */
	json TypeText(std::string_view a_utf8)
	{
		if (a_utf8.empty())
			throw ToolError(400, "keyboard type needs non-empty 'text'");
		const int units = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, a_utf8.data(), static_cast<int>(a_utf8.size()), nullptr, 0);
		if (units <= 0)
			throw ToolError(400, "keyboard type: 'text' is not valid UTF-8");
		if (units > kMaximumTypeUnits)
			throw ToolError(400, std::format("keyboard type: 'text' is {} UTF-16 units, over the {} allowed", units, kMaximumTypeUnits));
		std::wstring wide(static_cast<std::size_t>(units), L'\0');
		::MultiByteToWideChar(CP_UTF8, 0, a_utf8.data(), static_cast<int>(a_utf8.size()), wide.data(), units);

		const auto window = GameWindow();
		if (!window)
			throw ToolError(503, "the game's window was not found");
		for (const wchar_t unit : wide) {
			if (!::PostMessageW(window, WM_CHAR, static_cast<WPARAM>(unit), 1))
				throw ToolError(503, std::format("posting a character to the game's window failed (error {})", ::GetLastError()));
		}
		return json{ { "device", "keyboard" }, { "action", "type" }, { "units", units }, { "frame", game::CurrentFrame() } };
	}
}
