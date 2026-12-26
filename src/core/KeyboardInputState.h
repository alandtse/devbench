#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dvb
{
	// Keyboard keys use DirectInput (DIK/DXScanCode) values, matching Skyrim's native
	// keyboard device and the existing record/replay hotkey configuration.
	struct KeyboardKey
	{
		std::uint16_t scancode = 0;
		std::string   name;
	};

	std::optional<KeyboardKey>      ResolveKeyboardKey(std::string_view a_name);
	std::optional<KeyboardKey>      ResolveKeyboardKey(int a_scancode);
	const std::vector<KeyboardKey>& KeyboardKeyCatalog();

	// A key code below kMouseCodeBase is a DirectInput scan code on the keyboard device; from
	// kMouseCodeBase to kMouseCodeLast it is a mouse button, code - kMouseCodeBase being the engine's
	// mouse button id (left 0, right 1, middle 2).
	inline constexpr std::uint16_t kMouseCodeBase = 0x100;
	inline constexpr std::uint16_t kMouseCodeLast = 0x102;

	enum class EngineDevice
	{
		kKeyboard,
		kMouse,
	};

	// The button event the engine sees for a key code.
	struct EngineButton
	{
		EngineDevice device = EngineDevice::kKeyboard;
		std::int32_t id = 0;
	};

	EngineButton EngineButtonOf(std::uint16_t a_code);

	// The Windows virtual-key code of a catalog key on a US layout, left and right modifiers apart (leftShift is
	// VK_LSHIFT), or nullopt for a scan code the catalog does not name. Fallout 4's keyboard device reports virtual
	// keys where Skyrim's reports scan codes.
	std::optional<std::uint8_t> VirtualKeyOf(std::uint16_t a_scancode);

	// Every virtual key that reads as down while a key code is held, as Windows answers GetAsyncKeyState: a left or right
	// modifier also answers for the plain one (leftShift for VK_SHIFT). Mouse buttons included; empty for an unnamed code.
	std::vector<std::uint8_t> VirtualKeysAnswering(std::uint16_t a_code);

	// "directInputScanCode" or "mouseButton".
	const char* CodeDomainOf(std::uint16_t a_code);
	const char* EngineDeviceName(EngineDevice a_device);

	// Whether a button event already queued this poll takes the place of a held key's repeat: only a
	// press or hold (value > 0) of the same engine button does; a release of it does not.
	bool QueuedPressCovers(EngineButton a_queued, float a_value, std::uint16_t a_heldCode);

	struct KeyboardLease
	{
		KeyboardKey   key;
		std::string   owner;
		std::uint64_t generation = 0;
		std::int64_t  pressedAtMs = 0;
		std::int64_t  pressedAtGameMs = 0;
		std::int64_t  expiresAtMs = 0;
	};

	// The engine-facing heldDownSecs for a hold begun at a_pressedAtGameMs, measured in GAME seconds
	// so a hold keeps the same in-world meaning at any time scale. The lease itself still expires on
	// the wall clock: that is a safety bound, not a duration the game reads.
	float HeldDownSeconds(std::int64_t a_pressedAtGameMs, std::int64_t a_nowGameMs);

	enum class KeyboardAcquireStatus
	{
		kAcquired,
		kAlreadyOwned,
		kConflict
	};

	struct KeyboardAcquireResult
	{
		KeyboardAcquireStatus status = KeyboardAcquireStatus::kConflict;
		KeyboardLease         lease;
	};

	// Pure ownership/lease state. The game-facing layer serializes access and performs
	// the actual BSInputEventQueue writes; this class stays host-independent and unit-testable.
	class KeyboardLeaseTable
	{
	public:
		KeyboardAcquireResult Acquire(KeyboardKey a_key, std::string a_owner,
			std::int64_t a_nowMs, std::int64_t a_maxHoldMs, std::int64_t a_gameNowMs);

		std::optional<KeyboardLease> Find(std::uint16_t a_scancode) const;
		std::optional<KeyboardLease> Remove(std::uint16_t a_scancode,
			std::string_view a_owner, bool a_force = false);
		std::optional<KeyboardLease> RemoveExact(std::uint16_t a_scancode,
			std::uint64_t                                      a_generation);
		std::vector<KeyboardLease>   RemoveAll(std::optional<std::string_view> a_owner = std::nullopt);
		std::vector<KeyboardLease>   Snapshot() const;
		std::size_t                  Size() const noexcept { return m_leases.size(); }

	private:
		std::vector<KeyboardLease> m_leases;
		std::uint64_t              m_nextGeneration = 1;
	};
}
