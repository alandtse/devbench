#pragma once

#include "core/Hand.h"
#include "core/Json.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace RE
{
	class NiAVObject;
	class Setting;
}

namespace dvb
{
	class ToolRegistry;
	class EventBus;

	/// Register the Fallout 4 game tools (`inspect`, `console`, `menu`, `nodes`, `input`, `player`, `game`). The
	/// game-agnostic tools (`ping`, `memory`, `log`) come from
	/// dvb::tools::RegisterCommonTools.
	void RegisterGameTools(ToolRegistry& a_registry, EventBus& a_events);

	/// Register `nodes` (scene-graph traversal). Called by RegisterGameTools.
	void RegisterNodeTools(ToolRegistry& a_registry);

	/// Register `input` (VR tracked-set injection). Called by RegisterGameTools.
	void RegisterInputTool(ToolRegistry& a_registry, EventBus& a_events);

	/// Register `player` (power armor). Called by RegisterGameTools.
	void RegisterPlayerTool(ToolRegistry& a_registry);

	/// Register `game` (list, load and save games). Called by RegisterGameTools.
	void RegisterGameSaveTool(ToolRegistry& a_registry);

	/// The most UTF-16 units one keyboard `type` posts.
	inline constexpr int kMaximumTypeUnits = 1024;

	/// Any thread. `input` device='keyboard' action='type': posts text to the game's window (Keyboard_Fallout4.cpp).
	json TypeText(std::string_view a_utf8);

	/// Any thread. Runs one `game` tool action (Game_Fallout4.cpp); the console's load and save use it.
	json GameSaveHandler(const json& a_args);

	/// Main thread. Runs console commands now and returns their output (Tools_Fallout4.cpp).
	json RunConsoleCapture(const std::string& a_command, std::size_t a_maxLines);

	/// Main thread. A player node by name for Reach (Nodes_Fallout4.cpp).
	RE::NiAVObject* FindPlayerNode(std::string_view a_name, std::string_view a_root = {});
	/// Main thread. The Wand node that follows one physical controller (Nodes_Fallout4.cpp).
	RE::NiAVObject* WandNode(Hand a_hand);
	/// Main thread. The primary or secondary Wand slot's node, whichever controller drives it (Nodes_Fallout4.cpp).
	RE::NiAVObject* WandSlotNode(Role a_role);
	/// Main thread. True when bLeftHandedMode:VR makes the left controller the primary hand.
	bool LeftHandedMode();
	/// Any thread. The bLeftHandedMode:VR setting, or null on a runtime without it.
	RE::Setting* LeftHandedSetting();
}
