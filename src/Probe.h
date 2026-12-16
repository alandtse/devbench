#pragma once

#include "DevBenchAPI.h"
#include "Json.h"
#include "ToolRegistry.h"  // ToolContext, ToolDescriptor

namespace dvb::Probe
{
	/// The `probe` tool: record named per-frame scalars from plugins and read them back.
	ToolDescriptor BuildDescriptor();
	json           Handle(const json& a_args, const ToolContext& a_ctx);

	/// The C-ABI entry points (IDevBenchInterface001::RegisterProbe / UnregisterProbe).
	enum class RegisterResult
	{
		kRejected,  ///< invalid name or sampler, or the registry is full
		kAdded,
		kReplaced,  ///< the name existed; its sampler and context were swapped
	};
	RegisterResult Register(const char* a_name, const char* a_description, DevBenchAPI::ProbeFn a_sampler, void* a_ctx);

	/// Returns after any sampler call in flight on another thread has finished, so the caller may free its context.
	bool Unregister(const char* a_name);

	/// Main thread, once per engine frame (GameClock::Tick): samples every recorded probe.
	void OnFrame(int a_frame, double a_gameMs);
}
