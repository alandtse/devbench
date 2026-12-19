#pragma once

#include "DevBenchAPI.h"
#include "core/Json.h"
#include "core/ToolRegistry.h"  // ToolContext, ToolDescriptor

#include <memory>

namespace dvb::Probe
{
	/// Platform seam. Returns a token that keeps the per-frame tick running while it is
	/// held; the platform installs it once at load. Without one a recording cannot start.
	/// The kind a probe registration is reported under in the registration log.
	inline constexpr const char* kRegistrationKind = "probe";

	using EngageFn = std::shared_ptr<void> (*)();
	void SetEngage(EngageFn a_engage);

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
