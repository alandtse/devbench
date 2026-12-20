#pragma once

#include "core/Json.h"

#include "core/FixedStepLogic.h"
#include <cstdint>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dvb::CaptureBurstLogic
{
	inline constexpr int  kMaxCount = 240;
	inline constexpr int  kMaxEveryNFrames = 600;
	inline constexpr long kMaxTimeoutMs = 600000;
	inline constexpr int  kMinFixedFps = 20;
	inline constexpr int  kMaxFixedFps = 240;

	struct Subrect
	{
		double x{ 0.0 };
		double y{ 0.0 };
		double w{ 1.0 };
		double h{ 1.0 };
	};

	struct BurstRequest
	{
		int                    count{ 0 };
		int                    everyNFrames{ 1 };
		bool                   excludeUi{ true };
		std::optional<Subrect> subrect;
		long                   timeoutMs{ 0 };
		std::optional<int>     fixedFps;
	};

	/// Validates a `capture action='burst'` request. Nullopt with a_error set when a field is missing, not of its type, or
	/// outside its range.
	std::optional<BurstRequest> ParseBurst(const json& a_args, std::string& a_error);

	/// The provider `kind='auto'` uses: the only one, or else the only one whose key does not end in `.native` (a
	/// provider's low-fidelity fallback sits beside it under that suffix). Nullopt when the choice is ambiguous.
	std::optional<std::string> DefaultProvider(const std::vector<std::string>& a_keys);

	/// A file stem for a capture that named none; the sequence keeps two requests in one millisecond apart.
	std::string AutoCheckpointId(long long a_epochMs, unsigned long long a_sequence);

	/// True when a_name is `<a_prefix>_NNNN.png` with a four-digit index below a_count: a frame this burst writes.
	bool IsBurstFrame(std::string_view a_name, std::string_view a_prefix, int a_count);

	/// How long a burst may run before it is reported as timed out: it presents count * everyNFrames frames, assumed to run at no
	/// less than two frames a second, plus a fixed allowance.
	long DefaultTimeoutMs(int a_count, int a_everyNFrames);

	enum class State
	{
		kRunning,
		kDone,
		kFailed,
		kTimeout,
	};

	std::string_view StateName(State a_state);

	/// What a provider has reported about one burst, folded from its events.
	struct RunState
	{
		State       state{ State::kRunning };
		int         captured{ 0 };
		int         written{ 0 };
		int         dropped{ 0 };
		int         width{ 0 };
		int         height{ 0 };
		bool        uiExcluded{ false };
		std::string error;
		std::string manifestPath;
	};

	/// Folds one provider event into a_run when it is a burst event for a_requestId; false when it is not. A finished burst
	/// stays finished: later events do not change it.
	bool ApplyEvent(RunState& a_run, std::string_view a_requestId, std::string_view a_topic, const json& a_payload);

	/// A burst still running at a_elapsedMs past its timeout becomes a timeout.
	void ApplyTimeout(RunState& a_run, long a_elapsedMs, long a_timeoutMs);

	/// Whether a burst still needs its fixed step. Before dispatch and while running it does; past the reporting
	/// timeout the provider may still be capturing, so it keeps the step for as long again, then is abandoned.
	FixedStepLogic::Owner FixedStepOwner(State a_state, bool a_dispatched, long a_sinceDispatchMs, long a_timeoutMs);

	json StatusJson(const RunState& a_run);
}
