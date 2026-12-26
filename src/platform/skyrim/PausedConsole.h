#pragma once

#include <string>

namespace dvb::PausedConsole
{
	/// Opens the Console menu and waits for it, so that a_command changes the cell with the game paused; false = it was open
	/// already and stays. Throws ToolError(504) with nothing run when it does not open. Never on the main thread.
	[[nodiscard]] bool Open(const std::string& a_command);

	/// Hides the menu once the jump has arrived. Call after the command was queued; returns at once.
	void CloseAfterTravel();
}
