#pragma once

namespace dvb
{
	class EventBus;
	class ToolRegistry;
}

namespace dvb::AnimEvents
{
	/// The `anim` tool: publishes a watched actor's animation graph events on the event bus.
	void Register(ToolRegistry& a_registry, EventBus& a_events);
}
