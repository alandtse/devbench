#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "core/Json.h"

// Guarded process-memory access + the address-expression grammar the `memory` tool
// speaks. Split out of CommonTools.cpp because the SEH-guarded readers must live in
// functions with no C++ unwinding (MSVC forbids __try alongside objects needing
// destruction), and because this is the piece worth unit-testing on its own.
//
// PROVENANCE: this capability comes from the Fallout 4 VR scope investigation's
// in-plugin bench, where the debug loop was "attach x64dbg, find the struct, read
// eight bytes, detach". A reverse-engineering session spends most of its time
// reading and poking engine memory, and doing that over the same local endpoint as
// everything else is what makes an agent able to run the loop unattended.

namespace dvb::mem
{
	/// The running executable's image base and size, from its PE optional header.
	/// Cached; never throws. A heap pointer that merely happens to sit above the base
	/// is NOT in the image — callers use InImage to decide whether reporting an RVA
	/// would be meaningful or a plausible-looking lie.
	std::uintptr_t ImageBase();
	std::uintptr_t ImageSize();
	bool           InImage(std::uintptr_t a_va);

	/// SEH-guarded copies. A bad pointer from a bench request must never take the game
	/// down, so these return false instead of raising. noexcept and free of anything
	/// needing destruction, which is what lets them use __try/__except at all.
	bool SafeRead(const void* a_src, void* a_dst, std::size_t a_len) noexcept;
	bool SafeWrite(void* a_dst, const void* a_src, std::size_t a_len) noexcept;

	/// The dynamic class of the polymorphic object at `a_object`, read from its MSVC
	/// RTTI (vtable[-1] -> CompleteObjectLocator -> TypeDescriptor) with SafeRead only,
	/// so it never calls into the object — which is the point: it identifies what a
	/// pointer really is BEFORE anything trusts it enough to make a virtual call. A
	/// wrong struct offset yields a plausible-looking qword far more often than a
	/// faulting one; this is what turns "looks like a pointer" into "is a NiNode".
	/// Returns the demangled name ("NiNode", "ns::Foo"), or nullopt when the memory
	/// there is not a polymorphic object with RTTI.
	std::optional<std::string> RttiClassName(std::uintptr_t a_object);

	/// True if the object's dynamic class is `a_class`, or derives from it (matched
	/// against the demangled names in its RTTI base-class array). Same guarantees as
	/// RttiClassName: reads only, never calls.
	bool RttiIsA(std::uintptr_t a_object, std::string_view a_class);

	/// Resolve an address expression.
	///
	///   expr := term (('+' | '-') term)*
	///   term := '[' expr ']' | 'base' | 0xHEX | DEC
	///
	/// `base` is the executable's load base and `[x]` dereferences a qword, so an RVA
	/// out of a Ghidra session or a session note pastes in verbatim:
	///   base+0x1d98ff0        -> a function
	///   [base+0x6239340]+4    -> a field of a singleton reached through its pointer
	/// A dereference that faults fails the parse with the faulting address named,
	/// rather than returning a number that looks like an answer.
	/// A write's integer value as the bits to store: a JSON integer in the range of a_bytes
	/// (signed when a_signed), or a decimal or 0x hex string, which may give a signed type's
	/// bit pattern. Nothing for anything else.
	std::optional<std::uint64_t> ParseInteger(const json& a_value, std::size_t a_bytes, bool a_signed);

	/// Why a memory write is refused, with its HTTP status; status 0 allows it.
	struct Refusal
	{
		int         status = 0;
		const char* why = "";
	};
	Refusal WriteRefusal(bool a_writesAllowed, bool a_confirmed);

	bool ResolveAddress(std::string_view a_expr, std::uint64_t& a_out, std::string& a_error);
}
