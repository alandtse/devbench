#include "AnimEvents.h"

#include "FormLookup.h"
#include "core/EventBus.h"
#include "core/Json.h"
#include "core/MainThread.h"
#include "core/ToolRegistry.h"

#include <chrono>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace dvb::AnimEvents
{
	namespace
	{
		// One sink serves every watched graph; the event source tells which graph sent it (the player has a first- and a
		// third-person graph).
		class Sink : public RE::BSTEventSink<RE::BSAnimationGraphEvent>
		{
		public:
			EventBus* bus = nullptr;

			// Called without holding any engine lock: an event arrives while its source holds its own lock and then takes
			// m_mutex, so taking a source's lock under m_mutex could deadlock.
			void SetGraphIndex(const void* a_source, std::optional<unsigned> a_index)
			{
				std::lock_guard lock(m_mutex);
				if (a_index)
					m_graphs[a_source] = *a_index;
				else
					m_graphs.erase(a_source);
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent* a_event, RE::BSTEventSource<RE::BSAnimationGraphEvent>* a_source) override
			{
				if (!a_event || !a_event->holder || !bus)
					return RE::BSEventNotifyControl::kContinue;
				int graph = -1;
				{
					std::lock_guard lock(m_mutex);
					if (const auto it = m_graphs.find(a_source); it != m_graphs.end())
						graph = static_cast<int>(it->second);
				}
				const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
				bus->Publish("anim.event", json{
											   { "formId", std::format("0x{:08X}", a_event->holder->GetFormID()) },
											   { "graph", graph },
											   { "tag", a_event->tag.c_str() },
											   { "payload", a_event->payload.c_str() },
											   { "ms", ms },
										   });
				return RE::BSEventNotifyControl::kContinue;
			}

		private:
			std::mutex                                m_mutex;
			std::unordered_map<const void*, unsigned> m_graphs;
		};

		Sink g_sink;

		std::string StringArg(const json& a_args, const char* a_key)
		{
			const auto it = a_args.find(a_key);
			return it != a_args.end() && it->is_string() ? it->get<std::string>() : std::string{};
		}

		json Handle(const json& a_args, const ToolContext&)
		{
			const std::string action = StringArg(a_args, "action");
			if (action != "watch" && action != "unwatch")
				throw ToolError(400, "anim: action must be 'watch' or 'unwatch'");
			const std::string formId = StringArg(a_args, "formId");
			if (formId.empty())
				throw ToolError(400, "anim: formId is required");
			const bool watch = action == "watch";
			return MainThread::RunAndWait([watch, formId]() -> json {
				auto* form = FormLookup::LookupFormArg(formId);
				auto* actor = form ? form->As<RE::Actor>() : nullptr;
				if (!actor)
					throw ToolError(404, std::format("anim: '{}' is not an actor reference", formId));
				RE::BSAnimationGraphManagerPtr manager;
				if (!actor->GetAnimationGraphManager(manager) || !manager)
					throw ToolError(409, std::format("anim: {} has no animation graph (3D not loaded)", formId));
				unsigned index = 0;
				for (auto& graph : manager->graphs) {
					auto* source = graph->GetEventSource<RE::BSAnimationGraphEvent>();
					if (watch) {
						g_sink.SetGraphIndex(source, index);
						source->AddEventSink(&g_sink);  // a sink already registered is not added twice
					} else {
						source->RemoveEventSink(&g_sink);
						g_sink.SetGraphIndex(source, std::nullopt);
					}
					++index;
				}
				return json{ { "formId", std::format("0x{:08X}", actor->GetFormID()) }, { "watching", watch }, { "graphs", index },
					{ "activeGraph", manager->GetRuntimeData().activeGraph } };
			});
		}
	}

	void Register(ToolRegistry& a_registry, EventBus& a_events)
	{
		g_sink.bus = &a_events;
		ToolDescriptor anim;
		anim.name = "anim";
		anim.description =
			"Publish an actor's animation graph events on the event bus as topic 'anim.event' { formId, graph, tag, payload, ms }: "
			"clip annotations such as weaponSwing, preHitFrame, HitFrame and footsteps, and state events. action='watch' starts "
			"them for an actor reference (formId), 'unwatch' stops them; a graph rebuilt by a 3D reload or the actor's deletion "
			"stops them too. Each event carries the frame it fired in. A scenario step { waitFor: { topic: 'anim.event', match: "
			"{ formId, tag } } } checks the bus every pollMs (default 100 ms), so pollMs: 1 lets the next step follow the event "
			"closely. graph is the graph's index: the player has "
			"a first- and a third-person graph, and the reply's activeGraph is the one in use. ms is the wall clock in milliseconds.";
		anim.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "watch", "unwatch" }) } } },
								{ "formId", json{ { "type", "string" }, { "description", "the actor reference (hex FormID, e.g. 0x14, or EditorID)" } } },
							} },
			{ "required", json::array({ "action", "formId" }) },
		};
		a_registry.Register(std::move(anim), &Handle);
	}
}
