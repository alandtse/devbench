#pragma once

#include "core/Json.h"

#include <functional>
#include <future>

namespace dvb
{
	class EventBus;
	class ToolRegistry;

	// Register the versioned `input` tool. Keyboard and the atomic VR tracked-set capability
	// are advertised from kPostLoad; mutation reports 503 until their kInputLoaded seams exist.
	void RegisterInputTool(ToolRegistry& a_registry, EventBus& a_events);
	void MarkKeyboardInputReady();

	/// Runs a_fn on the game's input thread at the start of the next input poll, so an event it queues is mapped and
	/// dispatched in that same poll. Throws ToolError(503) before kInputLoaded, (504) when no poll came within 5 s.
	std::future<json> QueueAtInputPoll(std::function<json()> a_fn);

	// Called from lifecycle messages already running on Skyrim's main thread. It schedules an
	// off-thread release of only DevBench-owned synthetic keys; it must never wait/lock there.
	void ReleaseKeyboardInputForLifecycle(const char* a_reason);
}
