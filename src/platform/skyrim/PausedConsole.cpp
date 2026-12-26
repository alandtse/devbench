#include "PausedConsole.h"

#include "GameEvents.h"
#include "core/MainThread.h"
#include "core/ToolRegistry.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <format>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>

namespace dvb::PausedConsole
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		constexpr auto kMenuTimeout = std::chrono::seconds(2);
		constexpr auto kArrivalTimeout = std::chrono::seconds(10);  // counted from the last look the main thread did not answer
		constexpr auto kJumpBeforeTimeout = std::chrono::seconds(30);
		constexpr auto kLookInterval = std::chrono::milliseconds(20);
		constexpr int  kSteadyLooks = 5;
		constexpr int  kHideLooks = 2;  // the first is answered behind the hide, the second a frame later, when the menus have taken it

		enum class Stage
		{
			kFree,
			kOpening,
			kTraveling,
			kDropped,
		};

		// The one jump that holds the Console, from before it opens until it is seen closed.
		std::atomic<Stage> g_stage{ Stage::kFree };

		bool IsOpen(std::string_view a_menu)
		{
			return std::ranges::contains(GetOpenMenus(), a_menu);
		}

		template <class Done>
		bool WaitFor(Clock::duration a_timeout, Done a_done)
		{
			for (const auto deadline = Clock::now() + a_timeout; !a_done();) {
				if (Clock::now() >= deadline)
					return false;
				std::this_thread::sleep_for(kLookInterval);
			}
			return true;
		}

		void Send(RE::UI_MESSAGE_TYPE a_type)
		{
			SKSE::GetTaskInterface()->AddTask([a_type]() {
				if (auto* queue = RE::UIMessageQueue::GetSingleton())
					queue->AddMessage(RE::Console::MENU_NAME, a_type, nullptr);
			});
		}

		// Runs behind the queued command, so even the first answer is the state after it. Empty while the main thread is
		// still inside the change of cell, which can take longer than any task may wait.
		std::optional<bool> PlayerHas3D()
		{
			try {
				return MainThread::RunAndWait([]() -> json {
					const auto* player = RE::PlayerCharacter::GetSingleton();
					return player && player->Get3D();
				}).get<bool>();
			} catch (const std::exception&) {
				return std::nullopt;
			}
		}

		void WaitForArrival()
		{
			auto deadline = Clock::now() + kArrivalTimeout;
			for (int steady = 0; steady < kSteadyLooks && Clock::now() < deadline && !IsOpen(RE::LoadingMenu::MENU_NAME);) {
				const auto has3D = PlayerHas3D();
				if (!has3D)
					deadline = Clock::now() + kArrivalTimeout;
				steady = has3D.value_or(false) ? steady + 1 : 0;
				std::this_thread::sleep_for(kLookInterval);
			}
		}

		void HoldConsole()
		{
			while (g_stage.load() == Stage::kOpening)
				std::this_thread::sleep_for(kLookInterval);
			const bool opened = g_stage.load() == Stage::kTraveling;
			if (opened)
				WaitForArrival();
			Send(RE::UI_MESSAGE_TYPE::kHide);
			// Closed once is enough, whoever opens it again after that. A menu not seen open yet also looks closed while its
			// kShow is still queued, so that one counts only behind the hide.
			bool closed = false;
			for (int looks = 0; looks < kHideLooks || !closed;) {
				if (PlayerHas3D().has_value())
					++looks;
				if (opened || looks >= kHideLooks)
					closed = closed || !IsOpen(RE::Console::MENU_NAME);
				std::this_thread::sleep_for(kLookInterval);
			}
			g_stage.store(Stage::kFree);
		}

		bool Take()
		{
			auto free = Stage::kFree;
			return g_stage.compare_exchange_strong(free, Stage::kOpening);
		}
	}

	bool Open(const std::string& a_command)
	{
		if (!WaitFor(kJumpBeforeTimeout, Take))
			throw ToolError(504, std::format("the jump before this one has not ended within 30 s, so '{}' was not run", a_command));
		if (IsOpen(RE::Console::MENU_NAME)) {
			g_stage.store(Stage::kFree);
			return false;
		}
		try {
			std::thread(&HoldConsole).detach();
		} catch (const std::system_error& e) {
			g_stage.store(Stage::kFree);
			throw ToolError(500, std::format("no thread to close the Console menu again ({}), so '{}' was not run", e.what(), a_command));
		}
		Send(RE::UI_MESSAGE_TYPE::kShow);
		if (!WaitFor(kMenuTimeout, []() { return IsOpen(RE::Console::MENU_NAME); })) {
			g_stage.store(Stage::kDropped);
			throw ToolError(504, std::format("the Console menu did not open within 2 s, so '{}' was not run", a_command));
		}
		return true;
	}

	void CloseAfterTravel() noexcept
	{
		g_stage.store(Stage::kTraveling);
	}
}
