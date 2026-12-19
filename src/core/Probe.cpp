#include "core/Probe.h"

#include "core/ProbeLogic.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace dvb::Probe
{
	namespace
	{
		using namespace ProbeLogic;

		struct Entry
		{
			std::string          name;
			std::string          description;        // g_mutex
			DevBenchAPI::ProbeFn sampler = nullptr;  // call
			void*                ctx = nullptr;      // call
			std::atomic<bool>    alive{ true };
			std::recursive_mutex call;  // held while the sampler runs, so removal can wait for it
		};
		using EntryPtr = std::shared_ptr<Entry>;

		std::mutex            g_mutex;
		std::vector<EntryPtr> g_entries;
		std::vector<EntryPtr> g_columns;  // the entries bound to the current recording
		std::optional<Ring>   g_ring;
		std::shared_ptr<void> g_engaged;  // held while recording; keeps the platform tick running
		EngageFn              g_engage = nullptr;
		std::atomic<bool>     g_recording{ false };
		std::uint64_t         g_recordingId = 0;

		EntryPtr Find(std::string_view a_name)
		{
			const auto it = std::ranges::find_if(g_entries, [&](const EntryPtr& a_e) { return a_e->name == a_name; });
			return it == g_entries.end() ? nullptr : *it;
		}

		std::int64_t IntegerArg(const json& a_args, const char* a_name, std::int64_t a_default, std::int64_t a_min, std::int64_t a_max)
		{
			try {
				return ParseIntegerArgument(a_args, a_name, a_default, a_min, a_max);
			} catch (const std::invalid_argument& e) {
				throw ToolError(400, e.what());
			}
		}

		std::optional<std::uint64_t> RecordingIdArg(const json& a_args)
		{
			if (const auto it = a_args.find("recordingId"); it == a_args.end() || it->is_null())
				return std::nullopt;
			return static_cast<std::uint64_t>(IntegerArg(a_args, "recordingId", 0, 1, std::numeric_limits<std::int64_t>::max()));
		}

		void RequireRecording(const std::optional<std::uint64_t>& a_id)
		{
			if (a_id && (!g_ring || *a_id != g_recordingId))
				throw ToolError(409, std::format("recording {} is not the current recording; it was replaced or cleared", *a_id));
		}

		json State()
		{
			json out = json{ { "recording", g_recording.load(std::memory_order_relaxed) } };
			if (g_ring) {
				out["recordingId"] = g_recordingId;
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
				probes.push_back(json{ { "name", e->name }, { "description", e->description } });
			json out = State();
			out["probes"] = std::move(probes);
			return out;
		}

		json Start(const json& a_args)
		{
			const auto       frames = static_cast<std::size_t>(IntegerArg(a_args, "frames", kDefaultFrames, 1, kMaxFrames));
			std::scoped_lock lock{ g_mutex };
			if (g_recording.load(std::memory_order_relaxed))
				throw ToolError(409, "a recording is already running; stop it first");
			if (!g_engage)
				throw ToolError(501, "this game provides no per-frame tick, so probes cannot be recorded");
			std::vector<EntryPtr> columns;
			if (const auto it = a_args.find("names"); it != a_args.end() && !it->is_null()) {
				if (!it->is_array())
					throw ToolError(400, "names must be an array of probe names");
				for (const auto& n : *it) {
					const auto name = n.is_string() ? n.get<std::string>() : std::string{};
					const auto entry = Find(name);
					if (!entry)
						throw ToolError(404, std::format("no probe named '{}'; probe action=list shows the registered ones", name));
					if (std::ranges::find(columns, entry) == columns.end())
						columns.push_back(entry);
				}
			} else {
				columns = g_entries;
			}
			if (columns.empty())
				throw ToolError(422, "no probes are registered, so there is nothing to record");
			std::vector<std::string> names;
			for (const auto& e : columns)
				names.push_back(e->name);
			auto engaged = g_engage();
			g_ring.emplace(std::move(names), frames);
			g_columns = std::move(columns);
			++g_recordingId;
			g_engaged = std::move(engaged);
			g_recording.store(true, std::memory_order_release);
			return State();
		}

		json Stop(const json& a_args)
		{
			const auto       id = RecordingIdArg(a_args);
			std::scoped_lock lock{ g_mutex };
			RequireRecording(id);
			g_recording.store(false, std::memory_order_release);
			g_engaged.reset();
			g_columns.clear();
			return State();
		}

		json Read(const json& a_args)
		{
			const std::string format = a_args.value("format", std::string{ "json" });
			if (format != "json" && format != "csv")
				throw ToolError(400, "format must be 'json' or 'csv'");
			std::optional<std::int32_t> since;
			if (const auto it = a_args.find("sinceFrame"); it != a_args.end() && !it->is_null())
				since = static_cast<std::int32_t>(IntegerArg(a_args, "sinceFrame", 0, 0, std::numeric_limits<std::int32_t>::max()));
			const auto limit = static_cast<std::size_t>(IntegerArg(a_args, "limit", 0, 0, kMaxFrames));
			const bool includeSource = a_args.value("includeSource", false);
			const auto id = RecordingIdArg(a_args);

			std::scoped_lock lock{ g_mutex };
			RequireRecording(id);
			if (!g_ring)
				throw ToolError(409, "nothing recorded yet; probe action=start first");
			const auto rows = g_ring->Rows(since, limit);
			json       out = State();
			if (format == "csv")
				out["csv"] = ToCsv(g_ring->Names(), rows, includeSource);
			else
				out.update(ToJson(g_ring->Names(), rows, includeSource));
			return out;
		}

		json Clear(const json& a_args)
		{
			const auto       id = RecordingIdArg(a_args);
			std::scoped_lock lock{ g_mutex };
			RequireRecording(id);
			if (g_recording.load(std::memory_order_relaxed))
				throw ToolError(409, "a recording is running; stop it first");
			g_ring.reset();
			return State();
		}

		void Retire(const EntryPtr& a_entry)
		{
			a_entry->alive.store(false, std::memory_order_release);
			std::scoped_lock wait{ a_entry->call };
		}
	}

	void SetEngage(EngageFn a_engage)
	{
		std::scoped_lock lock{ g_mutex };
		g_engage = a_engage;
	}

	RegisterResult Register(const char* a_name, const char* a_description, DevBenchAPI::ProbeFn a_sampler, void* a_ctx)
	{
		if (!a_name || !a_sampler || !ValidName(a_name))
			return RegisterResult::kRejected;
		for (;;) {
			EntryPtr existing;
			{
				std::scoped_lock lock{ g_mutex };
				existing = Find(a_name);
				if (!existing) {
					if (g_entries.size() >= kMaxProbes)
						return RegisterResult::kRejected;
					auto entry = std::make_shared<Entry>();
					entry->name = a_name;
					entry->description = a_description ? a_description : "";
					entry->sampler = a_sampler;
					entry->ctx = a_ctx;
					g_entries.push_back(std::move(entry));
					return RegisterResult::kAdded;
				}
			}
			std::scoped_lock call{ existing->call };
			std::scoped_lock lock{ g_mutex };
			if (!existing->alive.load(std::memory_order_acquire))
				continue;
			existing->description = a_description ? a_description : "";
			existing->sampler = a_sampler;
			existing->ctx = a_ctx;
			return RegisterResult::kReplaced;
		}
	}

	bool Unregister(const char* a_name)
	{
		if (!a_name)
			return false;
		EntryPtr entry;
		{
			std::scoped_lock lock{ g_mutex };
			entry = Find(a_name);
			if (!entry)
				return false;
			std::erase(g_entries, entry);
		}
		Retire(entry);
		return true;
	}

	void OnFrame(int a_frame, double a_gameMs)
	{
		if (!g_recording.load(std::memory_order_acquire) || a_frame < 0)
			return;
		std::vector<EntryPtr> columns;
		std::uint64_t         recordingId = 0;
		{
			std::scoped_lock lock{ g_mutex };
			if (!g_ring || !g_recording.load(std::memory_order_relaxed))
				return;
			columns = g_columns;
			recordingId = g_recordingId;
		}
		std::vector<Cell> cells;
		cells.reserve(columns.size());
		for (const auto& e : columns) {
			Cell             cell{ std::numeric_limits<float>::quiet_NaN(), -1 };
			std::scoped_lock call{ e->call };
			if (e->alive.load(std::memory_order_acquire)) {
				float        value = 0.0f;
				std::int32_t source = a_frame;
				try {
					if (e->sampler(e->ctx, &value, &source)) {
						cell.value = value;
						cell.sourceFrame = source;
					}
				} catch (...) {
				}
			}
			cells.push_back(cell);
		}
		std::scoped_lock lock{ g_mutex };
		if (g_ring && g_recording.load(std::memory_order_relaxed) && g_recordingId == recordingId)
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
								{ "includeSource", json{ { "type", "boolean" }, { "description", "read: add a <name>.srcFrame column with the frame each value was measured on; without it each value sits at its sampling frame, so a late readback looks shifted" } } },
								{ "recordingId", json{ { "type", "integer" }, { "description", "stop/read/clear: act only on this recording (the recordingId start returned); 409 if it was replaced" } } },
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
			return Stop(a_args);
		if (action == "read")
			return Read(a_args);
		if (action == "clear")
			return Clear(a_args);
		throw ToolError(400, "action must be list, start, stop, read or clear");
	}
}
