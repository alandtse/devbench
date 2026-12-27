#include "OverlayInput.h"

#include "core/KeyboardInputState.h"

#include <Psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <filesystem>
#include <mutex>
#include <unordered_set>

namespace dvb::OverlayInput
{
	namespace
	{
		constexpr SHORT kDown = static_cast<SHORT>(0x8000);
		constexpr SHORT kToggled = 1;

		std::array<std::atomic<std::uint64_t>, 4> g_held{};
		std::atomic<std::uint64_t>                g_pointer{ 0 };  // the POINT, bit for bit
		std::atomic<std::uint64_t>                g_pointerUntil{ 0 };
		std::atomic<HWND>                         g_window{ nullptr };
		std::atomic<std::size_t>                  g_plugins{ 0 };

		bool Held(int a_vk)
		{
			return a_vk >= 0 && a_vk < 256 && (g_held[a_vk / 64].load(std::memory_order_relaxed) >> (a_vk % 64)) & 1;
		}

		bool PointerLeased()
		{
			return ::GetTickCount64() < g_pointerUntil.load(std::memory_order_acquire);
		}

		BOOL WINAPI CursorPos(LPPOINT a_point)
		{
			if (a_point && PointerLeased()) {
				*a_point = std::bit_cast<POINT>(g_pointer.load(std::memory_order_relaxed));
				return TRUE;
			}
			return ::GetCursorPos(a_point);
		}

		// Dear ImGui asks for the pointer only while its window is the foreground one.
		HWND WINAPI ForegroundWindow()
		{
			return PointerLeased() ? g_window.load(std::memory_order_relaxed) : ::GetForegroundWindow();
		}

		// An overlay that believes it is in front may also centre the pointer, which is the user's here.
		BOOL WINAPI PlaceCursor(int a_x, int a_y)
		{
			return PointerLeased() ? TRUE : ::SetCursorPos(a_x, a_y);
		}

		bool UserIsElsewhere()
		{
			return PointerLeased() && ::GetForegroundWindow() != g_window.load(std::memory_order_relaxed);
		}

		SHORT WINAPI AsyncKeyState(int a_vk)
		{
			const SHORT real = ::GetAsyncKeyState(a_vk);  // always asked: it clears "pressed since the last call"
			const SHORT seen = UserIsElsewhere() ? SHORT{ 0 } : real;
			return Held(a_vk) ? static_cast<SHORT>(seen | kDown) : seen;
		}

		SHORT WINAPI KeyState(int a_vk)
		{
			const SHORT real = ::GetKeyState(a_vk);
			const SHORT seen = UserIsElsewhere() ? static_cast<SHORT>(real & kToggled) : real;
			return Held(a_vk) ? static_cast<SHORT>(seen | kDown) : seen;
		}

		const void* AnswerFor(std::string_view a_import)
		{
			if (a_import == "GetCursorPos")
				return reinterpret_cast<const void*>(&CursorPos);
			if (a_import == "GetForegroundWindow")
				return reinterpret_cast<const void*>(&ForegroundWindow);
			if (a_import == "SetCursorPos")
				return reinterpret_cast<const void*>(&PlaceCursor);
			if (a_import == "GetAsyncKeyState")
				return reinterpret_cast<const void*>(&AsyncKeyState);
			if (a_import == "GetKeyState")
				return reinterpret_cast<const void*>(&KeyState);
			return nullptr;
		}

		bool IsOtherPlugin(HMODULE a_module)
		{
			HMODULE self = nullptr;
			::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&g_held), &self);
			if (a_module == self)
				return false;
			std::array<wchar_t, 1024> path{};
			const auto                length = ::GetModuleFileNameW(a_module, path.data(), static_cast<DWORD>(path.size()));
			if (length == 0 || length >= path.size())
				return false;
			const auto folder = std::filesystem::path(path.data()).parent_path();
			return _wcsicmp(folder.filename().c_str(), L"Plugins") == 0 && _wcsicmp(folder.parent_path().filename().c_str(), L"SKSE") == 0;
		}

		bool AnswerImports(HMODULE a_module)
		{
			const auto  base = reinterpret_cast<std::uintptr_t>(a_module);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
			const auto& table = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			bool        answered = false;
			if (!table.VirtualAddress)
				return answered;
			for (auto* dll = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + table.VirtualAddress); dll->Name; ++dll) {
				if (!dll->OriginalFirstThunk || _stricmp(reinterpret_cast<const char*>(base + dll->Name), "user32.dll") != 0)
					continue;
				const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + dll->OriginalFirstThunk);
				auto*       entries = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + dll->FirstThunk);
				for (; names->u1.AddressOfData; ++names, ++entries) {
					if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal))
						continue;
					const auto* answer = AnswerFor(reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name);
					if (!answer)
						continue;
					auto* const entry = reinterpret_cast<void**>(&entries->u1.Function);
					DWORD       protection = 0;
					if (!::VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &protection))
						continue;
					::InterlockedExchangePointer(entry, const_cast<void*>(answer));
					::VirtualProtect(entry, sizeof(void*), protection, &protection);
					answered = true;
				}
			}
			return answered;
		}
	}

	void Attach()
	{
		static std::mutex                  mutex;
		static std::unordered_set<HMODULE> seen;
		std::lock_guard                    lock(mutex);

		std::array<HMODULE, 1024> modules{};
		DWORD                     bytes = 0;
		if (!::K32EnumProcessModules(::GetCurrentProcess(), modules.data(), static_cast<DWORD>(sizeof(modules)), &bytes))
			return;
		const auto count = std::min(modules.size(), static_cast<std::size_t>(bytes) / sizeof(HMODULE));
		for (std::size_t i = 0; i < count; ++i) {
			if (seen.insert(modules[i]).second && IsOtherPlugin(modules[i]) && AnswerImports(modules[i]))
				g_plugins.fetch_add(1, std::memory_order_relaxed);
		}
	}

	void SetHeldKeys(const std::vector<std::uint16_t>& a_codes)
	{
		std::array<std::uint64_t, 4> bits{};
		for (const auto code : a_codes)
			for (const auto vk : VirtualKeysAnswering(code))
				bits[vk / 64] |= 1ull << (vk % 64);
		for (std::size_t i = 0; i < bits.size(); ++i)
			g_held[i].store(bits[i], std::memory_order_relaxed);
	}

	void LeasePointer(HWND a_window, POINT a_screen, int a_ms)
	{
		g_window.store(a_window, std::memory_order_relaxed);
		g_pointer.store(std::bit_cast<std::uint64_t>(a_screen), std::memory_order_relaxed);
		g_pointerUntil.store(::GetTickCount64() + static_cast<std::uint64_t>(a_ms), std::memory_order_release);
	}

	void ReleasePointer() noexcept
	{
		g_pointerUntil.store(0, std::memory_order_release);
	}

	json Status()
	{
		const auto until = g_pointerUntil.load(std::memory_order_acquire);
		const auto now = ::GetTickCount64();
		return json{ { "active", now < until }, { "remainingMs", now < until ? until - now : 0 }, { "plugins", g_plugins.load(std::memory_order_relaxed) } };
	}
}
