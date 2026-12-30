#pragma once

namespace dvb::RemovedClipGuard
{
	/// Hooks the engine's ActionScript value -> GFxValue conversion. A variable that still refers to a clip a frame change
	/// removed then reads as undefined, where the engine would read through null. Call once at load.
	void Install();

	/// The guard acts only on the thread that holds one: it must not hide another plugin's crash from a test.
	class Scope
	{
	public:
		Scope();
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;
	};
}
