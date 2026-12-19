#include "core/KeyboardInput.h"

#include "core/EventBus.h"
#include "core/KeyboardHost.h"
#include "core/KeyboardInputState.h"
#include "core/Log.h"
#include "core/ToolRegistry.h"
#include "core/VRInputState.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <format>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dvb::keyboard
{
	namespace
	{
		using namespace std::chrono;

		constexpr int  kReleaseAttempts = 5;
		constexpr auto kReleaseRetryDelay = milliseconds(100);
		constexpr auto kWatchdogRetryDelay = seconds(1);

		std::int64_t NowMs()
		{
			return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
		}

		int BoundedInteger(const json& a_object, const char* a_name, int a_default, int a_min, int a_max)
		{
			try {
				return static_cast<int>(ParseBoundedIntegerArgument(
					a_object, a_name, a_default, a_min, a_max));
			} catch (const std::invalid_argument& e) {
				throw ToolError(400, e.what());
			}
		}

		bool BooleanArgument(const json& a_object, const char* a_name, bool a_default)
		{
			if (!a_object.contains(a_name))
				return a_default;
			if (!a_object[a_name].is_boolean())
				throw ToolError(400, std::format("'{}' must be a boolean", a_name));
			return a_object[a_name].get<bool>();
		}

		KeyboardKey ParseKey(const json& a_args)
		{
			if (!a_args.contains("key"))
				throw ToolError(400, "keyboard action requires 'key' (a documented name or DirectInput scancode)");
			std::optional<KeyboardKey> key;
			if (a_args["key"].is_string())
				key = ResolveKeyboardKey(a_args["key"].get<std::string>());
			else if (a_args["key"].is_number_integer()) {
				const auto value = BoundedInteger(a_args, "key", 0, 0, kMouseCodeLast);
				key = ResolveKeyboardKey(value);
			} else
				throw ToolError(400, "'key' must be a string name or integer DirectInput scancode");
			if (!key)
				throw ToolError(400, std::format("unknown/invalid keyboard key {} — use action='capabilities' for names and scan codes", a_args["key"].dump()));
			return *key;
		}

		std::string ResolveOwner(const json& a_args, const ToolContext& a_ctx)
		{
			std::string owner;
			if (a_args.contains("owner")) {
				if (!a_args["owner"].is_string())
					throw ToolError(400, "'owner' must be a string");
				owner = a_args["owner"].get<std::string>();
			} else if (!a_ctx.clientId.empty()) {
				owner = "mcp:" + a_ctx.clientId;
			} else {
				owner = "rest:anonymous";
			}
			if (owner.empty() || owner.size() > 128)
				throw ToolError(400, "'owner' must contain 1..128 characters");
			return owner;
		}

		json KeyJson(const KeyboardKey& a_key)
		{
			const auto engine = EngineButtonOf(a_key.scancode);
			return json{ { "key", a_key.name }, { "scancode", a_key.scancode }, { "codeDomain", CodeDomainOf(a_key.scancode) },
				{ "engineDevice", EngineDeviceName(engine.device) }, { "engineId", kbhost::EngineId(a_key.scancode) } };
		}

		struct QueueResult
		{
			bool              pending = false;
			int               frame = -1;
			std::future<json> completion;
		};

		struct PendingRelease
		{
			std::future<json> completion;
			std::string       reason;
		};

		class KeyboardManager
		{
		public:
			static KeyboardManager& Get()
			{
				// Process-lifetime singleton: the bounded watchdog may still reference it
				// during DLL/process teardown, so deliberately do not run a static destructor.
				static auto* instance = new KeyboardManager();
				return *instance;
			}

			void SetEvents(EventBus& a_events)
			{
				std::lock_guard lock(m_mutex);
				m_events = &a_events;
			}

			json Status()
			{
				const auto now = NowMs();
				json       held = json::array();
				{
					std::lock_guard lock(m_mutex);
					for (const auto& lease : m_leases.Snapshot()) {
						json item = KeyJson(lease.key);
						item["owner"] = lease.owner;
						item["generation"] = lease.generation;
						item["heldForMs"] = std::max<std::int64_t>(0, now - lease.pressedAtMs);
						item["remainingMs"] = std::max<std::int64_t>(0, lease.expiresAtMs - now);
						held.push_back(std::move(item));
					}
				}
				return json{
					{ "contract", Contract() },
					{ "device", "keyboard" },
					{ "ready", kbhost::Ready() },
					{ "held", std::move(held) },
				};
			}

			json Down(const KeyboardKey& a_key, const std::string& a_owner, int a_maxHoldMs,
				bool a_requireFresh = false)
			{
				RequireReady();
				EnsureWatchdog();
				KeyboardAcquireResult acquired;
				QueueResult           queued;
				{
					std::lock_guard lock(m_mutex);
					if (m_leases.Size() >= kMaximumHeldKeys && !m_leases.Find(a_key.scancode))
						throw ToolError(409, std::format("keyboard synthetic hold limit reached ({}) — release a key or call releaseAll", kMaximumHeldKeys));
					if (const auto current = m_leases.Find(a_key.scancode);
						current && m_pendingReleases.contains(current->generation))
						throw ToolError(409, std::format("key '{}' has a pending release — retry after it completes", a_key.name));
					acquired = m_leases.Acquire(a_key, a_owner, NowMs(), a_maxHoldMs, kbhost::GameNowMs());
					if (acquired.status == KeyboardAcquireStatus::kConflict)
						throw ToolError(409, std::format("key '{}' is held by owner '{}'", a_key.name, acquired.lease.owner));
					if (acquired.status == KeyboardAcquireStatus::kAlreadyOwned) {
						if (a_requireFresh)
							throw ToolError(409, std::format("key '{}' is already held by this owner; a tap/sequence will not release an earlier hold", a_key.name));
						json result = EventResult("down", acquired.lease, false, false);
						result["alreadyHeld"] = true;
						return result;
					}
					m_latestGeneration.store(acquired.lease.generation, std::memory_order_release);
					try {
						queued = QueueButton(acquired.lease, true, 0.0F);
					} catch (...) {
						m_leases.RemoveExact(a_key.scancode, acquired.lease.generation);
						throw;
					}
					PublishLocked("down", acquired.lease, "request", queued.pending);
				}

				SignalWatchdog();
				return EventResult("down", acquired.lease, queued.pending, false, queued.frame);
			}

			json Up(const KeyboardKey& a_key, const std::string& a_owner, bool a_force = false,
				std::string_view a_reason = "request")
			{
				RequireReady();
				std::lock_guard lock(m_mutex);
				const auto      current = m_leases.Find(a_key.scancode);
				if (!current) {
					json result{ { "contract", Contract() }, { "device", "keyboard" },
						{ "action", "up" }, { "released", false }, { "notHeld", true } };
					result.update(KeyJson(a_key));
					return result;
				}
				if (!a_force && current->owner != a_owner)
					throw ToolError(409, std::format("key '{}' is held by owner '{}' (not '{}')", a_key.name, current->owner, a_owner));
				const auto queued = ReleaseLocked(*current, a_reason);
				return EventResult("up", *current, queued.pending, !queued.pending, queued.frame);
			}

			json Tap(const KeyboardKey& a_key, const std::string& a_owner, int a_durationMs)
			{
				json down = Down(a_key, a_owner, std::min(kMaximumMaxHoldMs, a_durationMs + 2000), true);
				// Always release below regardless of the wait's own outcome — a stalled wait must
				// not leave the key held, it only means durationMs itself wasn't honored.
				const bool stalled = !kbhost::SleepGameMs(a_durationMs);
				// If the release throws, the bounded lease remains and its watchdog makes a second attempt.
				json up = Up(a_key, a_owner);
				json result{
					{ "contract", Contract() },
					{ "device", "keyboard" },
					{ "action", "tap" },
					{ "durationMs", a_durationMs },
					{ "down", std::move(down) },
					{ "up", std::move(up) },
				};
				if (stalled)
					result["stalled"] = true;
				result.update(KeyJson(a_key));
				return result;
			}

			json Sequence(const json& a_args, const std::string& a_owner)
			{
				RequireReady();
				if (!a_args.contains("events") || !a_args["events"].is_array())
					throw ToolError(400, "action='sequence' requires an 'events' array");
				const auto& events = a_args["events"];
				if (events.empty() || events.size() > kMaximumSequenceEvents)
					throw ToolError(400, std::format("'events' must contain 1..{} entries", kMaximumSequenceEvents));

				// Validate the complete sequence before injecting anything. Persistent holds belong to
				// action='down'; a sequence is balanced by contract and cannot strand a modifier/key.
				std::unordered_set<std::uint16_t> balanced;
				int                               totalMs = 0;
				for (const auto& event : events) {
					if (!event.is_object())
						throw ToolError(400, "each sequence event must be an object");
					const std::string action = event.value("action", std::string("tap"));
					const int         afterMs = BoundedInteger(event, "afterMs", 0, 0, 10000);
					totalMs += afterMs;
					if (action == "wait") {
						totalMs += BoundedInteger(event, "durationMs", 0, 0, 10000);
						continue;
					}
					const auto key = ParseKey(event);
					if (action == "tap") {
						if (balanced.contains(key.scancode))
							throw ToolError(400, std::format("sequence taps key '{}' while it is held by an earlier sequence down", key.name));
						totalMs += BoundedInteger(event, "durationMs", kDefaultTapMs, 10, 5000);
					} else if (action == "down") {
						if (!balanced.insert(key.scancode).second)
							throw ToolError(400, std::format("sequence presses key '{}' twice without an intervening up", key.name));
					} else if (action == "up") {
						if (!balanced.erase(key.scancode))
							throw ToolError(400, std::format("sequence releases key '{}' without a matching sequence down", key.name));
					} else {
						throw ToolError(400, std::format("unknown sequence event action '{}' (tap|down|up|wait)", action));
					}
				}
				if (!balanced.empty())
					throw ToolError(400, "sequence contains an unbalanced down; add a matching up or use action='down' for a bounded persistent hold");
				if (totalMs > kMaximumSequenceMs)
					throw ToolError(400, std::format("sequence duration {}ms exceeds the {}ms limit", totalMs, kMaximumSequenceMs));

				json                       results = json::array();
				std::vector<KeyboardLease> opened;
				try {
					for (const auto& event : events) {
						const std::string action = event.value("action", std::string("tap"));
						json              result;
						if (action == "wait") {
							const int durationMs = BoundedInteger(event, "durationMs", 0, 0, 10000);
							if (!kbhost::SleepGameMs(durationMs))
								throw ToolError(504, "sequence wait stalled — the main thread did not advance game time within the wall-clock backstop");
							result = json{ { "action", "wait" }, { "durationMs", durationMs } };
						} else {
							const auto key = ParseKey(event);
							if (action == "tap") {
								result = Tap(key, a_owner, BoundedInteger(event, "durationMs", kDefaultTapMs, 10, 5000));
							} else if (action == "down") {
								result = Down(key, a_owner, std::min(kMaximumMaxHoldMs, totalMs + 2000), true);
								opened.push_back(KeyboardLease{ key, a_owner, result.value("generation", 0ull), 0, 0 });
							} else {
								result = Up(key, a_owner);
								std::erase_if(opened, [&](const KeyboardLease& a_lease) { return a_lease.key.scancode == key.scancode; });
							}
						}
						results.push_back(std::move(result));
						const int afterMs = BoundedInteger(event, "afterMs", 0, 0, 10000);
						if (afterMs && !kbhost::SleepGameMs(afterMs))
							throw ToolError(504, "sequence afterMs stalled — the main thread did not advance game time within the wall-clock backstop");
					}
				} catch (...) {
					for (const auto& lease : opened) {
						try {
							ReleaseGenerationWithRetry(lease.key.scancode, lease.generation, "sequenceFailure");
						} catch (const std::exception& e) {
							dlog::warn("devbench: sequence cleanup could not release '{}' (generation {}): {}",
								lease.key.name, lease.generation, e.what());
						}
					}
					throw;
				}

				return json{
					{ "contract", Contract() },
					{ "device", "keyboard" },
					{ "action", "sequence" },
					{ "owner", a_owner },
					{ "durationMs", totalMs },
					{ "eventsRun", results.size() },
					{ "results", std::move(results) },
				};
			}

			json ReleaseAll(const std::string& a_owner, bool a_all, std::string_view a_reason = "request")
			{
				RequireReady();
				std::vector<KeyboardLease> selected;
				{
					std::lock_guard lock(m_mutex);
					for (const auto& lease : m_leases.Snapshot())
						if (a_all || lease.owner == a_owner)
							selected.push_back(lease);
				}
				json released = json::array();
				json failed = json::array();
				json pending = json::array();
				for (const auto& lease : selected) {
					try {
						if (ReleaseGenerationWithRetry(lease.key.scancode, lease.generation, a_reason))
							released.push_back(KeyJson(lease.key));
						else {
							std::lock_guard lock(m_mutex);
							if (m_pendingReleases.contains(lease.generation))
								pending.push_back(KeyJson(lease.key));
						}
					} catch (const std::exception& e) {
						json item = KeyJson(lease.key);
						item["error"] = e.what();
						failed.push_back(std::move(item));
					}
				}
				return json{
					{ "contract", Contract() },
					{ "device", "keyboard" },
					{ "action", "releaseAll" },
					{ "owner", a_all ? "*" : a_owner },
					{ "released", std::move(released) },
					{ "failed", std::move(failed) },
					{ "pending", std::move(pending) },
				};
			}

			void RequestLifecycleRelease() noexcept
			{
				const auto cutoff = m_latestGeneration.load(std::memory_order_acquire);
				kbhost::CutRepeats(cutoff);
				if (!cutoff)
					return;
				RaiseLifecycleCutoff(cutoff);
				SignalWatchdog();
			}

		private:
			static void RequireReady()
			{
				if (!kbhost::Ready())
					throw ToolError(503, kbhost::NotReadyReason());
			}

			static QueueResult QueueButton(const KeyboardLease& a_lease, bool a_down, float a_heldSecs)
			{
				auto completion = kbhost::QueueButton(a_lease, a_down, a_heldSecs);
				if (completion.wait_for(milliseconds(0)) != std::future_status::ready)
					return { true, -1, std::move(completion) };
				return { false, completion.get().value("frame", -1), {} };
			}

			// Called under m_mutex. An empty future marks a failed release awaiting retry.
			QueueResult ReleaseLocked(const KeyboardLease& a_lease, std::string_view a_reason)
			{
				const auto        pending = m_pendingReleases.find(a_lease.generation);
				const std::string reason = pending != m_pendingReleases.end() ? pending->second.reason : std::string(a_reason);
				if (pending != m_pendingReleases.end() && pending->second.completion.valid()) {
					if (pending->second.completion.wait_for(milliseconds(0)) != std::future_status::ready)
						return { true, -1, {} };
					auto       completion = std::move(pending->second.completion);
					const auto result = completion.get();
					m_leases.RemoveExact(a_lease.key.scancode, a_lease.generation);
					PublishLocked("up", a_lease, reason, false);
					m_pendingReleases.erase(pending);
					return { false, result.value("frame", -1), {} };
				}

				const float heldSecs = HeldDownSeconds(a_lease.pressedAtGameMs, kbhost::GameNowMs());
				auto        queued = QueueButton(a_lease, false, heldSecs);
				if (queued.pending) {
					m_pendingReleases.insert_or_assign(a_lease.generation, PendingRelease{ std::move(queued.completion), reason });
				} else {
					m_leases.RemoveExact(a_lease.key.scancode, a_lease.generation);
					m_pendingReleases.erase(a_lease.generation);
				}
				SignalWatchdog();
				PublishLocked("up", a_lease, reason, queued.pending);
				return queued;
			}

			json EventResult(std::string_view a_action, const KeyboardLease& a_lease,
				bool a_pending, bool a_released, int a_frame = -1) const
			{
				json result{
					{ "contract", Contract() },
					{ "device", "keyboard" },
					{ "action", a_action },
					{ "owner", a_lease.owner },
					{ "generation", a_lease.generation },
					{ "accepted", true },
					{ "pending", a_pending },
					{ "released", a_released },
					{ "frame", a_frame },
				};
				result.update(KeyJson(a_lease.key));
				return result;
			}

			// Call while holding m_mutex so event order matches the serialized lease changes.
			// EventBus only queues here; subscriber callbacks run on its worker thread.
			void PublishLocked(std::string_view a_action, const KeyboardLease& a_lease,
				std::string_view a_reason, bool a_pending)
			{
				if (!m_events)
					return;
				json payload{
					{ "contractVersion", kContractVersion },
					{ "device", "keyboard" },
					{ "action", a_action },
					{ "owner", a_lease.owner },
					{ "generation", a_lease.generation },
					{ "reason", a_reason },
					{ "pending", a_pending },
				};
				payload.update(KeyJson(a_lease.key));
				m_events->Publish("input.keyboard", std::move(payload));
			}

			void EnsureWatchdog()
			{
				std::lock_guard lock(m_mutex);
				if (m_watchdogStarted)
					return;
				// Provision the sole watchdog before any key-down is admitted. Thread
				// construction failure therefore cannot strand an unmonitored lease.
				std::thread([this] { WatchdogLoop(); }).detach();
				m_watchdogStarted = true;
			}

			void WatchdogLoop() noexcept
			{
				for (;;) {
					std::vector<KeyboardLease> selected;
					const auto                 lifecycleCutoff = m_lifecycleCutoff.exchange(0, std::memory_order_acq_rel);
					const bool                 lifecycle = lifecycleCutoff != 0;
					{
						std::unique_lock lock(m_mutex);
						const auto       leases = m_leases.Snapshot();
						if (!lifecycle && leases.empty()) {
							const auto revision = m_watchdogRevision.load(std::memory_order_acquire);
							m_watchdogCv.wait(lock, [&] {
								return m_lifecycleCutoff.load(std::memory_order_acquire) != 0 ||
								       m_watchdogRevision.load(std::memory_order_acquire) != revision;
							});
							continue;
						}
						const auto now = NowMs();
						if (lifecycle) {
							for (const auto& lease : leases)
								if (lease.generation <= lifecycleCutoff || m_pendingReleases.contains(lease.generation))
									selected.push_back(lease);
						} else {
							const auto earliest = std::min_element(leases.begin(), leases.end(),
								[](const auto& a, const auto& b) { return a.expiresAtMs < b.expiresAtMs; });
							if (m_pendingReleases.empty() && earliest != leases.end() && earliest->expiresAtMs > now) {
								const auto revision = m_watchdogRevision.load(std::memory_order_acquire);
								m_watchdogCv.wait_for(lock, milliseconds(earliest->expiresAtMs - now), [&] {
									return m_lifecycleCutoff.load(std::memory_order_acquire) != 0 ||
									       m_watchdogRevision.load(std::memory_order_acquire) != revision;
								});
								continue;
							}
							for (const auto& lease : leases)
								if (lease.expiresAtMs <= now || m_pendingReleases.contains(lease.generation))
									selected.push_back(lease);
						}
					}

					bool retryPending = false;
					for (const auto& lease : selected) {
						try {
							ReleaseGenerationWithRetry(lease.key.scancode, lease.generation,
								lifecycle ? "lifecycle" : "leaseExpired");
						} catch (const std::exception& e) {
							retryPending = true;
							if (lifecycle)
								RaiseLifecycleCutoff(lifecycleCutoff);
							dlog::warn(
								"devbench: automatic keyboard release remains pending for {} "
								"(generation {}): {}",
								lease.key.name, lease.generation, e.what());
						}
					}
					std::unique_lock lock(m_mutex);
					if (retryPending)
						m_watchdogCv.wait_for(lock, kWatchdogRetryDelay);
					else if (!m_pendingReleases.empty())
						m_watchdogCv.wait_for(lock, kReleaseRetryDelay);
				}
			}

			void SignalWatchdog() noexcept
			{
				m_watchdogRevision.fetch_add(1, std::memory_order_release);
				m_watchdogCv.notify_all();
			}

			void RaiseLifecycleCutoff(std::uint64_t a_cutoff) noexcept
			{
				auto pending = m_lifecycleCutoff.load(std::memory_order_relaxed);
				while (pending < a_cutoff && !m_lifecycleCutoff.compare_exchange_weak(
												 pending, a_cutoff, std::memory_order_release, std::memory_order_relaxed)) {
				}
			}

			bool ReleaseGenerationWithRetry(std::uint16_t a_scancode, std::uint64_t a_generation,
				std::string_view a_reason)
			{
				for (int attempt = 1; attempt <= kReleaseAttempts; ++attempt) {
					try {
						return ReleaseGeneration(a_scancode, a_generation, a_reason);
					} catch (const ToolError& e) {
						if (e.code != 503 || attempt == kReleaseAttempts)
							throw;
						dlog::warn("devbench: keyboard release attempt {}/{} deferred: {}",
							attempt, kReleaseAttempts, e.what());
						std::this_thread::sleep_for(kReleaseRetryDelay);
					}
				}
				return false;
			}

			bool ReleaseGeneration(std::uint16_t a_scancode, std::uint64_t a_generation,
				std::string_view a_reason)
			{
				std::lock_guard lock(m_mutex);
				const auto      current = m_leases.Find(a_scancode);
				if (!current || current->generation != a_generation)
					return false;
				return !ReleaseLocked(*current, a_reason).pending;
			}

			std::mutex                                        m_mutex;
			std::condition_variable                           m_watchdogCv;
			KeyboardLeaseTable                                m_leases;
			std::unordered_map<std::uint64_t, PendingRelease> m_pendingReleases;
			EventBus*                                         m_events = nullptr;
			bool                                              m_watchdogStarted = false;
			std::atomic<std::uint64_t>                        m_latestGeneration{ 0 };
			std::atomic<std::uint64_t>                        m_lifecycleCutoff{ 0 };
			std::atomic<std::uint64_t>                        m_watchdogRevision{ 0 };
		};
	}

	void SetEvents(EventBus& a_events)
	{
		KeyboardManager::Get().SetEvents(a_events);
	}

	json Contract()
	{
		return json{ { "name", "devbench.input" },
			{ "version", json{ { "major", 2 }, { "minor", 0 } } } };
	}

	json Capabilities()
	{
		json keys = json::array();
		for (const auto& key : KeyboardKeyCatalog())
			keys.push_back(KeyJson(key));
		return json{
			{ "version", kContractVersion },
			{ "available", true },
			{ "ready", kbhost::Ready() },
			{ "injection", kbhost::Injection() },
			{ "encoding", "DirectInputScanCode" },
			{ "actions", json::array({ "status", "down", "up", "tap", "sequence", "releaseAll" }) },
			{ "defaultTapMs", kDefaultTapMs },
			{ "defaultMaxHoldMs", kDefaultMaxHoldMs },
			{ "maximumMaxHoldMs", kMaximumMaxHoldMs },
			{ "maximumHeldKeys", kMaximumHeldKeys },
			{ "maximumSequenceEvents", kMaximumSequenceEvents },
			{ "maximumSequenceMs", kMaximumSequenceMs },
			{ "keys", std::move(keys) },
			{ "mouseButtons", json{ { "codeBase", kMouseCodeBase }, { "codeDomain", "mouseButton" }, { "engineDevice", "mouse" }, { "keys", json::array({ "mouseLeft", "mouseRight", "mouseMiddle" }) } } },
		};
	}

	json Handle(const json& a_args, const ToolContext& a_ctx)
	{
		const std::string action = a_args.value("action", std::string("capabilities"));
		auto&             manager = KeyboardManager::Get();
		if (action == "status")
			return manager.Status();

		const std::string owner = ResolveOwner(a_args, a_ctx);
		if (action == "down")
			return manager.Down(ParseKey(a_args), owner,
				BoundedInteger(a_args, "maxHoldMs", kDefaultMaxHoldMs, 100, kMaximumMaxHoldMs));
		if (action == "up")
			return manager.Up(ParseKey(a_args), owner,
				a_ctx.internal && BooleanArgument(a_args, "force", false));
		if (action == "tap")
			return manager.Tap(ParseKey(a_args), owner,
				BoundedInteger(a_args, "durationMs", kDefaultTapMs, 10, 5000));
		if (action == "sequence")
			return manager.Sequence(a_args, owner);
		if (action == "releaseAll")
			return manager.ReleaseAll(owner,
				a_ctx.internal && BooleanArgument(a_args, "all", false));
		throw ToolError(400, std::format("unknown input action '{}' (capabilities|status|down|up|tap|sequence|releaseAll)", action));
	}

	void RejectExternalCleanup(const json& a_args, const ToolContext& a_ctx)
	{
		if (!a_ctx.internal && a_args.contains("force") && BooleanArgument(a_args, "force", false))
			throw ToolError(403, "cross-owner keyboard release is reserved for internal cleanup");
		if (!a_ctx.internal && a_args.contains("all") && BooleanArgument(a_args, "all", false))
			throw ToolError(403, "all-owner keyboard cleanup is reserved for internal lifecycle/replay paths");
	}

	void ReleaseForLifecycle() noexcept
	{
		// The lifecycle callback cannot take the manager mutex while another request is
		// waiting on the main thread. The already-provisioned bounded watchdog owns cleanup.
		KeyboardManager::Get().RequestLifecycleRelease();
	}
}
