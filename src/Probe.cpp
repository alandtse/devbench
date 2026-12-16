#include "Probe.h"

#include "GameClock.h"
#include "ProbeLogic.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>

namespace dvb::Probe
{
	namespace
	{
		using namespace ProbeLogic;

		struct Entry
		{
			std::string             name;
			std::string             description;
			DevBenchAPI::ProbeFn    sampler = nullptr;
			void*                   ctx = nullptr;
		};

		std::mutex                          g_mutex;
		std::vector<Entry>                  g_entries;
		std::optional<Ring>                 g_ring;
		std::unique_ptr<GameClock::Engaged> g_engaged;
		std::atomic<bool>                   g_recording{ false };

		const Entry* Find(std::string_view a_name)
		{
			const auto it = std::ranges::find(g_entries, a_name, &Entry::name);
			return it == g_entries.end() ? nullptr : &*it;
		}

		json State()
		{
			json out = json{ { "recording", g_recording.load(std::memory_order_relaxed) } };
			if (g_ring) {
				out["names"] = g_ring->Names();
				out["rows"] = g_ring->Size();
				out["capacity"] = g_ring->Capacity();
				out["dropped"] = g_ring->Dropped();
				out["missedFrames"] = g_ring->MissedFrames();
			}
			return out;
		}

		json List()
		{
			std::scoped_lock lock{ g_mutex };
			json             probes = json::array();
			for (const auto& e : g_entries)
				probes.push_back(json{ { "name", e.name }, { "description", e.description } });
			json out = State();
			out["probes"] = std::move(probes);
			return out;
		}

		json Start(const json& a_args)
		{
			const auto frames = ParseFrames(a_args);
			if (!frames)
				throw ToolError(400, std::format("frames must be an integer from 1 to {}", kMaxFrames));
			std::scoped_lock lock{ g_mutex };
			if (g_recording.load(std::memory_order_relaxed))
				throw ToolError(409, "a recording is already running; stop it first");
			std::vector<std::string> names;
			if (const auto it = a_args.find("names"); it != a_args.end() && !it->is_null()) {
				if (!it->is_array())
					throw ToolError(400, "names must be an array of probe names");
				for (const auto& n : *it) {
					const auto name = n.is_string() ? n.get<std::string>() : std::string{};
					if (!Find(name))
						throw ToolError(404, std::format("no probe named '{}'; probe action=list shows the registered ones", name));
					if (std::ranges::find(names, name) == names.end())
						names.push_back(name);
				}
			} else {
				for (const auto& e : g_entries)
					names.push_back(e.name);
			}
			if (names.empty())
				throw ToolError(422, "no probes are registered, so there is nothing to record");
			g_ring.emplace(std::move(names), *frames);
			g_engaged = std::make_unique<GameClock::Engaged>();
			g_recording.store(true, std::memory_order_release);
			return State();
		}

		json Stop()
		{
			std::scoped_lock lock{ g_mutex };
			g_recording.store(false, std::memory_order_release);
			g_engaged.reset();
			return State();
		}

		json Read(const json& a_args)
		{
			const std::string format = a_args.value("format", std::string{ "json" });
			if (format != "json" && format != "csv")
				throw ToolError(400, "format must be 'json' or 'csv'");
			std::optional<std::int32_t> since;
			if (const auto it = a_args.find("sinceFrame"); it != a_args.end() && !it->is_null()) {
				if (!it->is_number_integer())
					throw ToolError(400, "sinceFrame must be an integer");
				since = it->get<std::int32_t>();
			}
			const auto limit = a_args.value("limit", 0);
			if (limit < 0)
				throw ToolError(400, "limit must be 0 (all) or more");
			const bool includeSource = a_args.value("includeSource", false);

			std::scoped_lock lock{ g_mutex };
			if (!g_ring)
				throw ToolError(409, "nothing recorded yet; probe action=start first");
			const auto rows = g_ring->Rows(since, static_cast<std::size_t>(limit));
			json       out = State();
			if (format == "csv")
				out["csv"] = ToCsv(g_ring->Names(), rows, includeSource);
			else
				out.update(ToJson(g_ring->Names(), rows, includeSource));
			return out;
		}

		json Clear()
		{
			std::scoped_lock lock{ g_mutex };
			if (g_recording.load(std::memory_order_relaxed))
				throw ToolError(409, "a recording is running; stop it first");
			g_ring.reset();
			return State();
		}
	}

	bool Register(const char* a_name, const char* a_description, DevBenchAPI::ProbeFn a_sampler, void* a_ctx)
	{
		if (!a_name || !a_sampler || !ValidName(a_name))
			return false;
		std::scoped_lock lock{ g_mutex };
		Entry            entry{ a_name, a_description ? a_description : "", a_sampler, a_ctx };
		if (auto it = std::ranges::find(g_entries, entry.name, &Entry::name); it != g_entries.end()) {
			*it = std::move(entry);
			return false;
		}
		if (g_entries.size() >= kMaxProbes)
			return false;
		g_entries.push_back(std::move(entry));
		return true;
	}

	bool Unregister(const char* a_name)
	{
		if (!a_name)
			return false;
		std::scoped_lock lock{ g_mutex };
		const auto       it = std::ranges::find(g_entries, std::string_view{ a_name }, &Entry::name);
		if (it == g_entries.end())
			return false;
		g_entries.erase(it);
		return true;
	}

	void OnFrame(int a_frame, double a_gameMs)
	{
		if (!g_recording.load(std::memory_order_acquire) || a_frame < 0)
			return;
		struct Column
		{
			DevBenchAPI::ProbeFn sampler;
			void*                ctx;
		};
		std::vector<Column> columns;
		{
			std::scoped_lock lock{ g_mutex };
			if (!g_ring)
				return;
			for (const auto& name : g_ring->Names()) {
				const Entry* e = Find(name);
				columns.push_back(e ? Column{ e->sampler, e->ctx } : Column{ nullptr, nullptr });
			}
		}
		std::vector<Cell> cells;
		cells.reserve(columns.size());
		for (const auto& c : columns) {
			Cell cell{ std::numeric_limits<float>::quiet_NaN(), -1 };
			if (c.sampler) {
				float        value = 0.0f;
				std::int32_t source = a_frame;
				if (c.sampler(c.ctx, &value, &source)) {
					cell.value = value;
					cell.sourceFrame = source;
				}
			}
			cells.push_back(cell);
		}
		std::scoped_lock lock{ g_mutex };
		if (g_ring && g_recording.load(std::memory_order_relaxed))
			g_ring->Push(a_frame, a_gameMs, std::move(cells));
	}

	ToolDescriptor BuildDescriptor()
	{
		ToolDescriptor probe;
		probe.name = "probe";
		probe.description =
			"Record named scalar values from plugins once per engine frame and read them back as JSON or CSV, for judging fast "
			"motion such as grass flutter without screenshots. action='list' shows the registered probes and the recording; 'start' "
			"records `names` (default all) into a ring of `frames` rows; 'stop' ends it and keeps the buffer; 'read' returns rows "
			"with frame > sinceFrame (format json or csv); 'clear' empties the buffer. A row is the engine frame, the game clock in "
			"ms, and one value per probe (null or empty when a probe had none). `missedFrames` counts frames that passed with no "
			"row, such as a load or a stall; `dropped` counts rows the ring overwrote. Plugins add probes through the devbench API.";
		probe.inputSchema = json{
			{ "type", "object" },
			{ "required", json::array({ "action" }) },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "list", "start", "stop", "read", "clear" }) } } },
								{ "names", json{ { "type", "array" }, { "items", json{ { "type", "string" } } }, { "description", "start: probes to record; default every registered probe" } } },
								{ "frames", json{ { "type", "integer" }, { "description", "start: ring capacity in rows, 1 to 36000; default 3600" } } },
								{ "format", json{ { "type", "string" }, { "enum", json::array({ "json", "csv" }) }, { "description", "read: default json" } } },
								{ "sinceFrame", json{ { "type", "integer" }, { "description", "read: only rows with a later engine frame" } } },
								{ "limit", json{ { "type", "integer" }, { "description", "read: most rows to return, oldest first; 0 = all" } } },
								{ "includeSource", json{ { "type", "boolean" }, { "description", "read: add a <name>.srcFrame column with the frame each value was measured on" } } },
							} },
		};
		return probe;
	}

	json Handle(const json& a_args, const ToolContext&)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action == "list")
			return List();
		if (action == "start")
			return Start(a_args);
		if (action == "stop")
			return Stop();
		if (action == "read")
			return Read(a_args);
		if (action == "clear")
			return Clear();
		throw ToolError(400, "action must be list, start, stop, read or clear");
	}
}
