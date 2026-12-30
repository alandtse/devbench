#include "RemovedClipGuard.h"

#include "core/PrologueScan.h"

#include <cstring>
#include <span>

namespace dvb::RemovedClipGuard
{
	namespace
	{
		thread_local bool t_inScope = false;

		// The engine's ActionScript value -> GFxValue conversion, behind every read: the member walk, GetMember,
		// GetElement, GetVariable and an Invoke result. A variable can outlive the clip it refers to (a frame change
		// removed it); the engine then resolves the clip to null and reads through it, before a visitor is called.
		struct ToGFxValue
		{
			static void thunk(RE::GFxMovieRoot* a_root, RE::GASEnvironment* a_env, const std::uint8_t* a_value, RE::GFxValue* a_out)
			{
				static constexpr std::uint8_t kUndefined[0x20]{};  // a value's first byte is its type, 0 = undefined
				constexpr std::uint8_t        kClip = 7;           // a clip's handle, at +8, outlives the clip
				if (t_inScope && *a_value == kClip) {
					auto* const           handle = *reinterpret_cast<void* const*>(a_value + 8);
					RE::GRenderer::Cxform cxform;  // the cheapest read that resolves the handle and reports a missing clip
					if (!handle || !RE::GFxValue::ObjectInterface(a_root).GetCxform(handle, &cxform))
						a_value = kUndefined;
				}
				func(a_root, a_env, a_value, a_out);
			}
			static inline decltype(&thunk) func = nullptr;
		};
	}

	void Install()
	{
		// Checked in Ghidra on SE 1.5.97, AE 1.6.1170 and VR 1.4.15. VR by offset: the VR address library has no 80193.
		const REL::Relocation<std::uintptr_t> target{ REL::VariantID(80193, 82214, 0xF24A00) };
		const auto                            code = std::span(reinterpret_cast<const std::uint8_t*>(target.address()), 32);
		const std::size_t                     length = SafePrologueLength(code);
		if (length == 0) {
			logs::warn("devbench: gfx removed-clip guard not installed: the conversion's first bytes are not a known prologue");
			return;
		}
		// The copied prologue, then an absolute jump behind it.
		constexpr std::uint8_t jump[]{ 0xFF, 0x25, 0, 0, 0, 0 };
		const std::uintptr_t   resume = target.address() + length;
		auto&                  trampoline = SKSE::GetTrampoline();
		auto*                  original = static_cast<std::uint8_t*>(trampoline.allocate(length + sizeof(jump) + sizeof(resume)));
		std::memcpy(original, code.data(), length);
		std::memcpy(original + length, jump, sizeof(jump));
		std::memcpy(original + length + sizeof(jump), &resume, sizeof(resume));
		ToGFxValue::func = reinterpret_cast<decltype(ToGFxValue::func)>(original);
		trampoline.write_branch<5>(target.address(), reinterpret_cast<std::uintptr_t>(&ToGFxValue::thunk));
		logs::info("devbench: gfx removed-clip guard installed ({} byte prologue)", length);
	}

	Scope::Scope() { t_inScope = true; }
	Scope::~Scope() { t_inScope = false; }
}
