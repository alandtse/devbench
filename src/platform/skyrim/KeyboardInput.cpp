#include "KeyboardInput.h"

#include "GameClock.h"
#include "MouseInput.h"
#include "OverlayInput.h"
#include "ReachControl.h"
#include "core/EventBus.h"
#include "core/GameState.h"
#include "core/KeyboardHost.h"
#include "core/KeyboardInput.h"
#include "core/KeyboardInputState.h"
#include "core/MainThread.h"
#include "core/MainThreadTask.h"
#include "core/ToolRegistry.h"
#include "core/TypedText.h"
#include "core/VRInput.h"
#include "core/VRInputState.h"

#include <RE/B/BSInputEventQueue.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <format>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace dvb
{
	namespace
	{
		using namespace std::chrono;

		std::atomic<bool> g_inputReady{ false };

		RE::INPUT_DEVICE DeviceOf(std::uint16_t a_code)
		{
			return EngineButtonOf(a_code).device == EngineDevice::kMouse ? RE::INPUT_DEVICE::kMouse : RE::INPUT_DEVICE::kKeyboard;
		}

		// Unsigned on purpose: an std::int32_t id binds BSInputEventQueue's VR-only AddButtonEvent overload, which does
		// nothing on SE/AE, instead of the AddEvent<ButtonEvent> template every runtime uses.
		std::uint32_t IdCodeOf(std::uint16_t a_code) { return static_cast<std::uint32_t>(EngineButtonOf(a_code).id); }

		// An interned empty string, not a null BSFixedString: MenuControls only forwards keys whose userEvent is non-null.
		// Leaked so it is not released at exit.
		const RE::BSFixedString& DeviceUserEvent()
		{
			static const auto* empty = new RE::BSFixedString("");
			return *empty;
		}

		std::int64_t NowMs()
		{
			return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
		}

		std::int64_t GameNowMs()
		{
			return static_cast<std::int64_t>(GameClock::Now());
		}

		// A synthetic hold reads its duration off the game clock, so the clock must run while any
		// key is held. Balanced through g_holdsClock, since other consumers engage it too.
		std::atomic<bool> g_holdsClock{ false };

		void EngageForHold()
		{
			bool expected = false;
			if (g_holdsClock.compare_exchange_strong(expected, true))
				GameClock::Engage();
		}

		void DisengageForHold()
		{
			if (g_holdsClock.exchange(false))
				GameClock::Disengage();
		}

		struct RepeatingKey
		{
			std::uint16_t scancode;
			std::uint64_t generation;
			std::int64_t  pressedAtGameMs;
			std::int64_t  expiresAtMs;
		};

		// Only PollKeyboard accesses the held state and the engine input queue.
		// SKSE tasks can run after input dispatch and lose events at the queue reset.
		std::vector<RepeatingKey>                            g_repeatingKeys;
		std::atomic<std::uint64_t>                           g_repeatCutoff{ 0 };
		std::mutex                                           g_typingMutex;      // one text at a time: two would mix their letters at the polls
		std::atomic<std::uint32_t>                           g_lifecycles{ 0 };  // loads and new games begun; a text that sees one more stops
		std::mutex                                           g_inputTasksMutex;
		std::vector<std::shared_ptr<MainThread::QueuedTask>> g_inputTasks;

		void PublishHeldKeys()
		{
			std::vector<std::uint16_t> codes;
			for (const auto& key : g_repeatingKeys)
				codes.push_back(key.scancode);
			OverlayInput::SetHeldKeys(codes);
		}

		std::future<json> RunAtInputPoll(std::function<json()> a_fn)
		{
			const auto deadline = steady_clock::now() + seconds(5);
			auto       invocation = std::make_shared<MainThread::QueuedTask>(std::move(a_fn), deadline);
			auto       future = invocation->GetFuture();
			{
				std::lock_guard lock(g_inputTasksMutex);
				g_inputTasks.push_back(invocation);
			}
			if (future.wait_until(deadline) == std::future_status::ready)
				return future;
			const bool abandoned = invocation->Abandon();
			{
				std::lock_guard lock(g_inputTasksMutex);
				std::erase(g_inputTasks, invocation);
			}
			if (future.wait_for(milliseconds(0)) == std::future_status::ready)
				return future;
			if (abandoned)
				throw MainThread::TaskTimeout(false, "keyboard input polling did not start within 5000ms. Queued input abandoned");
			return future;
		}

		void PollKeyboard(CONTEXT&)
		{
			std::vector<std::shared_ptr<MainThread::QueuedTask>> tasks;
			{
				std::lock_guard lock(g_inputTasksMutex);
				tasks.swap(g_inputTasks);
			}
			for (const auto& task : tasks)
				task->Run();
			const auto cutoff = g_repeatCutoff.load(std::memory_order_acquire);
			std::erase_if(g_repeatingKeys, [=](const auto& key) { return key.generation <= cutoff; });
			PublishHeldKeys();
			if (g_repeatingKeys.empty()) {
				DisengageForHold();
				return;
			}
			auto* queue = RE::BSInputEventQueue::GetSingleton();
			if (!queue)
				return;
			const auto now = NowMs();
			const auto gameNow = GameNowMs();
			for (const auto& key : g_repeatingKeys) {
				if (now >= key.expiresAtMs)
					continue;
				if (queue->buttonEventCount >= RE::BSInputEventQueue::MAX_BUTTON_EVENTS)
					break;
				// Do not emit a held event in the same poll as the initial down; a queued release of the
				// same button does not stand in for it.
				bool queued = false;
				for (auto* event = queue->GetQueueHead(); event; event = event->next) {
					const auto* button = event->AsButtonEvent();
					if (!button || (button->device != RE::INPUT_DEVICE::kKeyboard && button->device != RE::INPUT_DEVICE::kMouse))
						continue;
					const EngineButton seen{ button->device == RE::INPUT_DEVICE::kMouse ? EngineDevice::kMouse : EngineDevice::kKeyboard,
						static_cast<std::int32_t>(button->GetIDCode()) };
					if (QueuedPressCovers(seen, button->Value(), key.scancode)) {
						queued = true;
						break;
					}
				}
				if (!queued) {
					const float heldSecs = HeldDownSeconds(key.pressedAtGameMs, gameNow);
					queue->AddButtonEvent(DeviceOf(key.scancode), 0, IdCodeOf(key.scancode), 1.0F, heldSecs, DeviceUserEvent());
				}
			}
		}

		// Text fields read character events, not key events. The engine's queue holds only a few a frame, so a longer text
		// takes several polls.
		json TypeText(std::string_view a_utf8)
		{
			if (!kbhost::Ready())
				throw ToolError(503, kbhost::NotReadyReason());
			const auto       units = TypedUnits(a_utf8);
			std::unique_lock lock(g_typingMutex, std::try_to_lock);
			if (!lock.owns_lock())
				throw ToolError(409, "a text is already being typed; retry when it finishes");
			const auto lifecycle = g_lifecycles.load(std::memory_order_acquire);
			for (std::size_t sent = 0; sent < units.size();) {
				auto added = RunAtInputPoll([&units, sent, lifecycle]() -> json {
					if (g_lifecycles.load(std::memory_order_acquire) != lifecycle)
						throw ToolError(409, std::format("a load or new game stopped the typing after {} of {} units", sent, units.size()));
					auto* queue = RE::BSInputEventQueue::GetSingleton();
					if (!queue)
						throw ToolError(503, "BSInputEventQueue unavailable");
					std::size_t next = sent;
					for (; next < units.size() && queue->charEventCount < RE::BSInputEventQueue::MAX_CHAR_EVENTS; ++next)
						queue->AddCharEvent(static_cast<std::uint32_t>(units[next]));
					return next - sent;
				});
				sent += added.get().get<std::size_t>();
			}
			return json{ { "device", "keyboard" }, { "action", "type" }, { "units", units.size() }, { "frame", game::CurrentFrame() } };
		}

		json HandleInputImpl(const json& a_args, const ToolContext& a_ctx)
		{
			if (!a_args.is_object())
				throw ToolError(400, "input arguments must be an object");
			const std::string action = a_args.value("action", std::string("capabilities"));
			if (action == "capabilities") {
				json keys = keyboard::Capabilities();
				keys["actions"].push_back("type");
				keys["maximumTypeUnits"] = kMaximumTypeUnits;
				return json{
					{ "contract", keyboard::Contract() },
					{ "capabilities", json{
										  { "keyboard", std::move(keys) },
										  { "mouse", json{ { "actions", json::array({ "move", "down", "up", "tap", "click", "status" }) }, { "buttons", json::array({ "left", "right", "middle" }) }, { "coordinates", "game-window client pixels" }, { "overlay", true } } },
										  { "vrTrackedSet", VRInputCapabilities() },
									  } },
				};
			}
			if (a_args.contains("device") && !a_args["device"].is_string())
				throw ToolError(400, "'device' must be a string");
			const std::string device = a_args.value("device", std::string("keyboard"));
			if (IsVRInputDevice(device)) {
				// Reach is Skyrim's own; the shared VR input core knows only sequences and pose.
				if (ReachControl::IsAction(action))
					return ReachControl::Handle(action, a_args, a_ctx);
				return HandleVRInput(a_args, a_ctx);
			}
			if (action == "releaseAll")
				OverlayInput::ReleasePointer();
			if (device == "mouse") {
				if (action == "move" || action == "status")
					return HandleMousePointer(a_args);
				// Buttons are the keyboard path's mouse keys; 'click' is a tap.
				static const std::map<std::string, std::string, std::less<>> kButtons{ { "left", "mouseLeft" }, { "right", "mouseRight" }, { "middle", "mouseMiddle" } };
				const auto                                                   button = kButtons.find(a_args.value("button", std::string("left")));
				if (button == kButtons.end())
					throw ToolError(400, "mouse 'button' must be left, right or middle");
				json keyed = a_args;
				keyed["device"] = "keyboard";
				keyed["key"] = button->second;
				keyed["action"] = action == "click" ? std::string("tap") : action;
				json result = keyboard::Handle(keyed, a_ctx);
				result["device"] = "mouse";
				return result;
			}
			if (device != "keyboard")
				throw ToolError(400, "input contract v2 supports device='keyboard', 'mouse' or 'vrTrackedSet'");
			if (action == "type") {
				if (!a_args.contains("text") || !a_args["text"].is_string())
					throw ToolError(400, "keyboard type needs a string 'text'");
				return TypeText(a_args["text"].get<std::string>());
			}
			return keyboard::Handle(a_args, a_ctx);
		}

		json HandleInput(const json& a_args, const ToolContext& a_ctx)
		{
			try {
				keyboard::RejectExternalCleanup(a_args, a_ctx);
				return HandleInputImpl(a_args, a_ctx);
			} catch (const json::exception& e) {
				throw ToolError(400, std::format("invalid keyboard input JSON: {}", e.what()));
			}
		}
	}

	void RegisterInputTool(ToolRegistry& a_registry, EventBus& a_events)
	{
		keyboard::SetEvents(a_events);
		ToolDescriptor input;
		input.name = "input";
		input.description =
			"Versioned synthetic input interface. action='capabilities' (default) returns the exact "
			"contract/version, readiness, limits, injection path, supported actions, and complete "
			"keyboard name→DirectInput-scan-code catalog (plus mouseLeft/mouseRight/mouseMiddle, codes 256-258, injected as "
			"mouse button events; each key lists its codeDomain, engineDevice and engineId, and mouseLeft is the left mouse "
			"button, which is attack only under the default bindings and outside menus); "
			"clients MUST capability-negotiate rather "
			"than assuming this tool exists. Contract v1 implements device='keyboard' using Skyrim's "
			"own BSInputEventQueue (not Windows SendInput, so window focus is irrelevant). 'status' "
			"reports readiness and every synthetic held key with owner/lease timing. 'down' starts a "
			"bounded owned hold (default maxHoldMs 5000; automatic up on expiry); repeated down by the "
			"same owner is idempotent and another owner gets 409. 'up' releases that owner's key; "
			"cross-owner force is reserved for internal cleanup. Releasing an unheld key is an idempotent "
			"no-op. 'tap' emits down, waits durationMs (default 50), then up. 'sequence' executes a "
			"prevalidated balanced array of tap/down/up/wait events (optional afterMs); it rejects an "
			"unbalanced hold before injecting anything and releases keys acquired by the sequence on "
			"failure. 'type' (text, up to 1024 UTF-16 units) queues the text as the characters typing it makes, a few a "
			"frame, one text at a time (409): a text field with the focus (the console, an ImGui menu) takes those, not the key events. "
			"'releaseAll' releases this owner only; all-owner cleanup is internal-only. Pending "
			"releases retain their leases until completion. 'up' returns pending=true and released=false, "
			"and 'releaseAll' lists those keys in pending rather than released. Every "
			"lease watchdog retries a failed automatic release until it succeeds or becomes obsolete. "
			"owner defaults to the MCP session id or rest:anonymous; automation should "
			"supply a stable task owner. DevBench also releases owned keys on load/new-game and emits "
			"input.keyboard events for accepted down/up transitions. Contract v2 also implements "
			"device='vrTrackedSet': read-only observe returns the current physical OpenVR HMD and both controllers; "
			"one prevalidated timestamped sequence whose every frame atomically "
			"contains HMD, left-controller, and right-controller pose plus both controllers' complete "
			"OpenVR button/touch/axis state. It is applied at the OpenVR compositor/system boundary, is "
			"always asynchronous, has one owner, passes the real runtime through when inactive, and "
			"returns a controlToken required for external stop. A sequence carrying the running sequence's "
			"controlToken replaces its frames in place, without handing the devices back to the physical "
			"controllers in between (same controller indices required). Failed controller-index restoration remains "
			"retryable through that token. Ad-hoc sequences stop on lifecycle boundaries; recording replay "
			"may explicitly survive the load/new-game events it is reproducing. Poses only ever come from a whole "
			"tracked-set frame, so they cannot come from different clocks; the one per-controller action is press. "
			"device='vrTrackedSet' action='press' (hand, buttons and / or stick, durationMs default 100, delayMs) holds named buttons on one controller "
			"for durationMs on top of the active sequence or reach hold, as its owner (409 otherwise); trigger and grip also "
			"drive their analog axis to 1.0, and the controller packet number moves on at press start and end. stick [x, y] "
			"(-1..1, y up) pushes that controller's thumbstick and lets it back to center when the press ends. Each hand has "
			"its own press, so presses on both hands overlap; a new press on a hand replaces its last. It ends with "
			"the sequence. capabilities.vrTrackedSet.pressButtons lists the names. "
			"device='mouse': 'move' (x, y in game-window client pixels) sets the engine's menu cursor "
			"and, with focusWindow=true, brings the game window to the foreground and sets the OS cursor so overlays that read it "
			"(ImGui) see the pointer; overlay=true instead answers the overlays of SKSE plugins with that point for maxHoldMs (default 5000, "
			"again on each move, released by releaseAll or a load), and the user's pointer and window order stay; keys and buttons held "
			"here read as down to those overlays too; 'down'/'up'/'tap'/'click' (button left|right|middle, default left) press through the same "
			"engine input queue as the keyboard; 'status' reports the cursors and window focus. "
			"device='vrTrackedSet' action='reach' places one or both hands next to nodes of the player: "
			"it calibrates how a tracking-space move shows up in the world, injects the tracked set, re-reads the hand and "
			"target nodes after each settle (the body follows the arms, so a node moves when a hand reaches it) and corrects "
			"until every hand is within toleranceUnits, then holds holdMs; 'head' optionally aims the HMD at the hands or a "
			"node. A hand's calibration from a reach that converged is reused while the player faces the same way (within "
			"0.5 deg), re-anchored by one rest sample; calibrate='always' measures it again, and a load drops it. "
			"It returns { queued, runId } at once; action='reachStatus' (runId) reports { phase (queued | calibrating | "
			"reaching | holding | done | failed | stopped), iteration, worstErrorDistance, per hand { hand, node, error, errorDistance, handToNode }, "
			"calibration { left?, right?: measured | reused }, error, active, stopping (a stop was requested and the run is still releasing) }, and 'reachStop' ends it. One reach runs at a time (409); while it runs it replaces the HMD and both "
			"controllers like a sequence, and it ends at a load. Fingers are not driven.";
		input.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "capabilities", "status", "down", "up", "tap", "type", "click", "move", "sequence", "stop", "releaseAll", "press", "reach", "reachStatus", "reachStop" }) } } },
								{ "device", json{ { "type", "string" }, { "enum", json::array({ "keyboard", "mouse", "vrTrackedSet" }) }, { "description", "mutation/status device; omit for capabilities" } } },
								{ "x", json{ { "type", "number" }, { "description", "mouse move: client-pixel x" } } },
								{ "y", json{ { "type", "number" }, { "description", "mouse move: client-pixel y" } } },
								{ "button", json{ { "type", "string" }, { "enum", json::array({ "left", "right", "middle" }) }, { "description", "mouse down/up/tap/click: button (default left)" } } },
								{ "focusWindow", json{ { "type", "boolean" }, { "description", "mouse move: bring the game window to the foreground and set the OS cursor too (default false)" } } },
								{ "overlay", json{ { "type", "boolean" }, { "description", "mouse move: let plugin overlays (ImGui menus) see the pointer there for maxHoldMs without touching the real one (default false)" } } },
								{ "key", json{ { "oneOf", json::array({ json{ { "type", "string" } }, json{ { "type", "integer" }, { "minimum", 1 }, { "maximum", 258 } } }) }, { "description", "down/up/tap: documented key name, raw DirectInput scancode (1-255), or mouse button code (256-258 = mouseLeft / mouseRight / mouseMiddle)" } } },
								{ "text", json{ { "type", "string" }, { "minLength", 1 }, { "description", "keyboard type: the text, as typed characters (up to 1024 UTF-16 units)" } } },
								{ "owner", json{ { "type", "string" }, { "minLength", 1 }, { "maxLength", 128 }, { "description", "stable task/session owner; defaults to MCP session id or rest:anonymous" } } },
								{ "durationMs", json{ { "type", "integer" }, { "minimum", 10 }, { "maximum", 10000 }, { "description", "keyboard: tap duration (default 50, max 5000); sequence tap/wait event duration. vrTrackedSet press: how long the buttons / stick stay held (default 100)" } } },
								{ "maxHoldMs", json{ { "type", "integer" }, { "minimum", 100 }, { "maximum", keyboard::kMaximumMaxHoldMs }, { "description", "down safety lease (default 5000); automatic up at expiry. mouse move with overlay: how long overlays see that pointer" } } },
								{ "force", json{ { "type", "boolean" }, { "description", "internal cleanup only; external true is rejected" } } },
								{ "all", json{ { "type", "boolean" }, { "description", "internal cleanup only; external true is rejected" } } },
								{ "events", json{ { "type", "array" }, { "minItems", 1 }, { "maxItems", keyboard::kMaximumSequenceEvents }, { "description", "sequence: balanced [{action:tap|down|up|wait,key?,durationMs?,afterMs?}]" }, { "items", json{ { "type", "object" } } } } },
								{ "frames", json{ { "type", "array" }, { "minItems", 1 }, { "maxItems", kMaximumVRTrackedFrames }, { "description", "vrTrackedSet sequence: monotonic atomic frames; each requires tMs, originCode, hmd, left, right; controller objects carry packetNumber/pressed/touched/five axes" }, { "items", json{ { "type", "object" } } } } },
								{ "tailMs", json{ { "type", "integer" }, { "minimum", 10 }, { "maximum", 1000 }, { "description", "vrTrackedSet sequence: final-state visibility before automatic release (default 50ms)" } } },
								{ "controlToken", json{ { "type", "string" }, { "description", "vrTrackedSet stop/releaseAll: opaque token returned by sequence start. sequence: the running sequence's token replaces its frames in place" } } },
								{ "surviveLifecycle", json{ { "type", "boolean" }, { "description", "internal recording replay only; external true is rejected" } } },
								{ "hand", json{ { "type", "string" }, { "enum", json::array({ "left", "right" }) }, { "description", "press: the physical controller" } } },
								{ "buttons", json{ { "type", "array" }, { "minItems", 1 }, { "items", json{ { "type", "string" }, { "enum", json::array({ "trigger", "grip", "a", "b", "thumbstick" }) } } }, { "description", "press: buttons held together (trigger, grip, a = A/X, b = B/Y, thumbstick = click); optional with stick" } } },
								{ "stick", json{ { "type", "array" }, { "minItems", 2 }, { "maxItems", 2 }, { "items", json{ { "type", "number" }, { "minimum", -1 }, { "maximum", 1 } } }, { "description", "press: thumbstick deflection [x, y] held for durationMs (x right, y up), then back to center; touches the stick, does not click it" } } },
								{ "delayMs", json{ { "type", "integer" }, { "minimum", 0 }, { "maximum", 30000 }, { "description", "press: wait this long before pressing (default 0)" } } },
								{ "hands", json{ { "type", "object" }, { "description", "reach: {left?:{node,root?,front?,offset?:[x,y,z]}, right?:{...}} - put that hand node-relative: next to a node of the player, front world units in front of it along the facing, plus a world offset; root 'firstPerson' searches the first-person 3D instead of the body ('player', default); at least one hand" } } },
								{ "calibrate", json{ { "type", "string" }, { "enum", json::array({ "auto", "always" }) }, { "description", "reach: 'auto' (default) reuses a hand's calibration while the player's yaw is unchanged; 'always' measures it again" } } },
								{ "head", json{ { "type", "object" }, { "description", "reach: {lookAt:'hands'|<node name>, back?:0.5, up?:0.3, pos?:[x,y,z], eyeHeight?} - aim the HMD at the hands or a node from back meters behind and up meters above it (tracking space), or from pos; eyeHeight (0..3) sets the head's height in tracking meters, e.g. 1.6 to frame low targets from standing height" } } },
								{ "holdMs", json{ { "type", "integer" }, { "minimum", 100 }, { "maximum", 1798000 }, { "description", "reach: how long to hold the final pose (default 10000)" } } },
								{ "iterations", json{ { "type", "integer" }, { "minimum", 1 }, { "maximum", 10 }, { "description", "reach: correction passes (default 4)" } } },
								{ "toleranceUnits", json{ { "type", "number" }, { "minimum", 0.05 }, { "maximum", 50 }, { "description", "reach: converged when each hand is within this many world units of its target (default 1)" } } },
								{ "approachUnits", json{ { "type", "number" }, { "minimum", 0 }, { "maximum", 200 }, { "description", "reach: world units behind the target, along the facing, the first approach starts from (default 15)" } } },
								{ "runId", json{ { "type", "integer" }, { "minimum", 1 }, { "description", "reachStatus: the run (default the latest)" } } },
							} },
		};
		a_registry.Register(std::move(input), &HandleInput);
	}

	namespace kbhost
	{
		bool Ready() { return g_inputReady.load(std::memory_order_relaxed); }

		const char* NotReadyReason()
		{
			return "keyboard input is advertised but not ready — SKSE kInputLoaded has not completed; inspect input capabilities/status and retry";
		}

		const char* Injection() { return "Skyrim.BSInputEventQueue"; }

		std::int32_t EngineId(std::uint16_t a_code) { return EngineButtonOf(a_code).id; }

		/**
		 * Runs at the start of the next input poll, so the press or release is in the queue before Skyrim maps and
		 * dispatches it, and adds a press to the keys PollKeyboard repeats.
		 */
		std::future<json> QueueButton(const KeyboardLease& a_lease, bool a_down, float a_heldSecs)
		{
			if (a_down)
				OverlayInput::Attach();
			return RunAtInputPoll([=]() -> json {
				if (a_down && a_lease.generation <= g_repeatCutoff.load(std::memory_order_acquire))
					throw ToolError(503, "keyboard press cancelled by game load");
				auto* queue = RE::BSInputEventQueue::GetSingleton();
				if (!queue)
					throw ToolError(503, "Skyrim BSInputEventQueue unavailable");
				if (queue->buttonEventCount >= RE::BSInputEventQueue::MAX_BUTTON_EVENTS)
					throw ToolError(503, "Skyrim keyboard input queue is full for this frame — retry after the next frame");
				if (a_down) {
					g_repeatingKeys.push_back({ a_lease.key.scancode, a_lease.generation, a_lease.pressedAtGameMs, a_lease.expiresAtMs });
					EngageForHold();
				} else {
					std::erase_if(g_repeatingKeys, [&](const auto& key) { return key.scancode == a_lease.key.scancode; });
					if (g_repeatingKeys.empty())
						DisengageForHold();
				}
				queue->AddButtonEvent(DeviceOf(a_lease.key.scancode), 0, IdCodeOf(a_lease.key.scancode),
					a_down ? 1.0F : 0.0F, a_down ? 0.0F : a_heldSecs, DeviceUserEvent());
				return json{ { "frame", game::CurrentFrame() } };
			});
		}

		void CutRepeats(std::uint64_t a_generation) noexcept { g_repeatCutoff.store(a_generation, std::memory_order_release); }

		std::int64_t GameNowMs() { return dvb::GameNowMs(); }

		bool SleepGameMs(int a_gameMs) { return GameClock::SleepMs(a_gameMs); }
	}

	std::future<json> QueueAtInputPoll(std::function<json()> a_fn)
	{
		if (!kbhost::Ready())
			throw ToolError(503, kbhost::NotReadyReason());
		return RunAtInputPoll(std::move(a_fn));
	}

	void MarkKeyboardInputReady()
	{
		if (g_inputReady.load(std::memory_order_relaxed))
			return;
		REL::Relocation<std::uintptr_t> poll{ RELOCATION_ID(67315, 68617) };
		// PollInputDevices begins with two five-byte register saves on SE, AE and VR.
		// Emit before control mapping and dispatch so every input sink sees the hold.
		constexpr std::uint8_t prologue[]{ 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18 };
		if (std::memcmp(reinterpret_cast<const void*>(poll.address()), prologue, sizeof(prologue)) != 0) {
			logs::error("devbench: unexpected input polling prologue (keyboard input unavailable)");
			return;
		}
		g_repeatingKeys.reserve(keyboard::kMaximumHeldKeys);
		if (!SKSE::stl::install_context_hook(poll.address(), sizeof(prologue), &PollKeyboard, sizeof(prologue))) {
			logs::error("devbench: failed to install keyboard input polling hook");
			return;
		}
		g_inputReady.store(true, std::memory_order_relaxed);
		logs::info("devbench: keyboard input API ready (contract v{}, Skyrim BSInputEventQueue)", keyboard::kContractVersion);
	}

	void ReleaseKeyboardInputForLifecycle(const char* a_reason)
	{
		if (!g_inputReady.load(std::memory_order_relaxed))
			return;
		(void)a_reason;
		g_lifecycles.fetch_add(1, std::memory_order_acq_rel);
		OverlayInput::ReleasePointer();
		keyboard::ReleaseForLifecycle();
	}
}
