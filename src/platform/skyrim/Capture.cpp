#include "Capture.h"

#include "FixedStep.h"
#include "TimeScaleControl.h"
#include "core/CaptureBurstLogic.h"
#include "core/Config.h"
#include "core/EventBus.h"
#include "core/GameState.h"
#include "core/MainThread.h"
#include "core/Ssim.h"
#include "core/ToolExtensions.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace dvb::Capture
{
	namespace
	{
		namespace fs = std::filesystem;
		using namespace std::chrono;

		EventBus*                g_events = nullptr;
		std::string              g_captureDir = "Data/SKSE/Plugins/devbench/captures";
		long                     g_captureTimeoutMs = 8000;
		long                     g_captureSettleMs = 500;  // not consumed here yet — read by the Part 2 checkpoint macro
		std::vector<std::string> g_captureScanDirs = { "", "Screenshots" };

		std::atomic<std::uint64_t> g_requestSeq{ 0 };
		std::atomic<int>           g_inFlight{ 0 };

		// Marks a capture in flight, so a concurrent time-scale change is refused (see
		// TimeScaleControl::Set) rather than racing the frame being captured.
		struct Capturing
		{
			Capturing() { g_inFlight.fetch_add(1, std::memory_order_acq_rel); }
			~Capturing() { g_inFlight.fetch_sub(1, std::memory_order_acq_rel); }
			Capturing(const Capturing&) = delete;
			Capturing& operator=(const Capturing&) = delete;
		};

		std::string GenericPath(const fs::path& a_p)
		{
			return Utf8(fs::path(a_p.generic_wstring()));  // forward slashes, per the provider contract
		}

		struct HandleCloser
		{
			void operator()(HANDLE a_handle) const noexcept
			{
				if (a_handle && a_handle != INVALID_HANDLE_VALUE)
					CloseHandle(a_handle);
			}
		};
		using UniqueHandle = std::unique_ptr<void, HandleCloser>;

		// The final on-disk path behind a_p, as UTF-8 with forward slashes; empty when it cannot be resolved.
		std::string RealPath(const fs::path& a_p)
		{
			UniqueHandle h(CreateFileW(a_p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
				OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
			if (!h || h.get() == INVALID_HANDLE_VALUE)
				return {};
			std::wstring buf(MAX_PATH, L'\0');
			DWORD        n = GetFinalPathNameByHandleW(h.get(), buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
			if (n >= buf.size()) {
				buf.resize(n + 1);
				n = GetFinalPathNameByHandleW(h.get(), buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
			}
			if (n == 0 || n >= buf.size())
				return {};
			buf.resize(n);
			if (buf.starts_with(L"\\\\?\\UNC\\"))
				buf = L"\\\\" + buf.substr(8);
			else if (buf.starts_with(L"\\\\?\\"))
				buf = buf.substr(4);
			return Utf8(fs::path(buf).generic_wstring());
		}

		// Advisory only: never turns a capture that was written into a failure. The handle lookup is
		// synchronous on arbitrary storage, so it runs only when the caller asks for it.
		void AddPathInfo(json& a_result, const fs::path& a_p, bool a_resolve) noexcept
		{
			try {
				const bool usvfs = GetModuleHandleW(L"usvfs_x64.dll") != nullptr;
				a_result["usvfsLoaded"] = usvfs;
				std::string real;
				if (a_resolve) {
					real = RealPath(a_p);
					a_result["realPath"] = real.empty() ? json(nullptr) : json(real);
				}
				if (usvfs) {
					std::error_code ec;
					const fs::path  absolute = fs::absolute(a_p, ec);
					if (real.empty() || real == Utf8(absolute.generic_wstring()))
						a_result["pathNote"] =
							"a usvfs module (Mod Organizer 2's virtual file system) is loaded in the game, so 'path' may be "
							"a virtual Data path that lands elsewhere on disk (often MO2's overwrite folder)" +
							std::string(a_resolve ? " and the handle did not reveal another place" : "; pass resolveRealPath:true to look it up") +
							". Set captureDir (or outDir) outside the game folder for a path that is the same inside and outside the game.";
				}
			} catch (...) {
				a_result["realPath"] = nullptr;
				a_result["pathNote"] = "the capture was written; looking up where it really is on disk failed";
			}
		}

		// Checked before any provider is chosen, so another failure never hides the corrective message.
		void RejectMisnamedArgs(const json& a_args)
		{
			if (a_args.contains("id"))
				throw ToolError(400, "capture: the file stem is 'checkpointId', not 'id'");
			if (a_args.contains("deleteSource"))
				throw ToolError(400, "capture: deleting the game's own screenshot is 'cleanup':true, not 'deleteSource'");
		}

		// recording/variant/checkpointId all become single path SEGMENTS under the capture
		// root (never a sub-path) -- reject anything that could escape it (a separator, "..",
		// or a bare ".") instead of silently building a path outside g_captureDir/outDir.
		void ValidatePathSegment(std::string_view a_field, const std::string& a_value)
		{
			if (a_value.empty() || a_value == "." || a_value == ".." ||
				a_value.find('/') != std::string::npos || a_value.find('\\') != std::string::npos)
				throw ToolError(400, std::format("invalid '{}': must be a single path segment (no '/', '\\\\', '.', or '..')", a_field));
		}

		std::string CheckpointIdOf(const json& a_args)
		{
			const std::string given = a_args.value("checkpointId", std::string{});
			if (!given.empty())
				return given;
			static std::atomic<unsigned long long> sequence{ 0 };
			return CaptureBurstLogic::AutoCheckpointId(
				duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count(), sequence.fetch_add(1, std::memory_order_relaxed));
		}

		// ---- game root / directory scanning (shared by the native fallback and inspect kind=screenshots) ----

		struct ScannedFile
		{
			fs::path           path;
			std::uintmax_t     size = 0;
			fs::file_time_type mtime{};
		};

		std::vector<ScannedFile> ScanDirs(const std::vector<fs::path>& a_dirs)
		{
			std::vector<ScannedFile>          out;
			static constexpr std::string_view kExts[] = { ".bmp", ".png", ".jpg", ".jpeg", ".dds" };
			for (const auto& dir : a_dirs) {
				std::error_code ec;
				for (const auto& e : fs::directory_iterator(dir, ec)) {
					if (!e.is_regular_file(ec))
						continue;
					const std::string ext = e.path().extension().string();
					std::string       extLower = ext;
					std::transform(extLower.begin(), extLower.end(), extLower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					if (std::find(std::begin(kExts), std::end(kExts), extLower) == std::end(kExts))
						continue;
					std::error_code sizeEc, timeEc;
					out.push_back({ e.path(), e.file_size(sizeEc), e.last_write_time(timeEc) });
				}
			}
			return out;
		}

		// True only when no other handle is open on the file — the deterministic "is the writer
		// still holding it" probe (a size-stability check alone can false-positive under OS write
		// buffering; a magic-byte check can't prove completeness since the header is written first).
		bool IsWriterDone(const fs::path& a_p)
		{
			HANDLE h = CreateFileW(a_p.c_str(), GENERIC_READ, 0 /*no sharing*/, nullptr,
				OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (h == INVALID_HANDLE_VALUE)
				return false;  // ERROR_SHARING_VIOLATION (or similar) → the writer still holds it
			CloseHandle(h);
			return true;
		}

		bool CopyWithRetry(const fs::path& a_from, const fs::path& a_to, std::string& a_err)
		{
			for (int i = 0; i < 5; ++i) {
				std::error_code ec;
				fs::copy_file(a_from, a_to, fs::copy_options::overwrite_existing, ec);
				if (!ec)
					return true;
				a_err = ec.message();
				std::this_thread::sleep_for(milliseconds(50 * (1 << i)));  // 50…800ms
			}
			return false;
		}

		// ---- scene stamp (best-effort correlation metadata; never fails the capture) ----

		json ReadSceneStamp()
		{
			try {
				return MainThread::RunAndWait([]() -> json {
					json  j;
					auto* pc = RE::PlayerCharacter::GetSingleton();
					if (pc) {
						if (auto* cell = pc->GetParentCell())
							j["cellFormID"] = cell->GetFormID();
						if (auto* ws = pc->GetWorldspace())
							j["worldspaceFormID"] = ws->GetFormID();
					}
					if (auto* cal = RE::Calendar::GetSingleton())
						j["gameHour"] = cal->GetHour();
					if (auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather)
						j["weatherFormID"] = sky->currentWeather->GetFormID();
					return j;
				},
					milliseconds(1000));
			} catch (const ToolError&) {
				// e.g. a stalled main thread -- a scene stamp is enrichment, not a requirement;
				// the capture itself already succeeded by the time this runs.
				return json::object();
			}
		}

		// ---- image comparison (SSIM) ----
		//
		// The ONLY comparison logic devbench itself owns — a fast, single-checkpoint pass/fail
		// verdict inline in the capture response ("replayed -> matched" in one call). This does
		// NOT replace tests/http/visual.py, which stays devbench's own batch/corpus-scoring tool
		// (many recordings, per-checkpoint config files, --visual-update across a whole tree) —
		// that job needs an ecosystem (report generation, golden management across many files)
		// that has no business being native code. This one only answers "did THIS capture match
		// THIS golden," using the same threshold/regions JSON shape visual.py already defined, so
		// a region written for one is copy-pasteable to the other.
		//
		// Decided via a real bounded debate (cross-model, independent judge): the principled line
		// for what belongs in-process is NOT "small code stays in, big code stays out" — it's
		// "provider-shaped external-ecosystem concerns stay out (why D3D11 capture is a provider
		// extension); closed-form deterministic math on data devbench already holds stays in."
		// SSIM has one universal definition and runs on two buffers devbench already has (one
		// just came out of the capture call this same request made) — there's no competing
		// "SSIM provider" ecosystem to be agnostic about the way there is for rendering backends.
		//
		// The actual decode/crop/SSIM math lives in Ssim.h/.cpp — a module with zero RE/SKSE
		// dependency, so it's unit-testable in the host-independent devbench-tests target (see
		// tests/Ssim_test.cpp) with no game required. This file only resolves a relative golden
		// path against GameRoot() before calling in.

		// Mirrors tests/http/visual.py's capture_inconclusive_reason(): a sceneMismatch, any
		// `degraded` stamp, or a native-fallback capture all mean "don't trust this as a real
		// verdict." Computed HERE, once, in the result every caller already reads — a live
		// multi-checkpoint test surfaced that without this, an LLM (or any caller) had to
		// re-derive the same judgment from raw `sceneMismatch`/`degraded`/`provider` fields
		// every time, which both surfaces (native and visual.py) would inevitably drift on.
		void ComputeInconclusive(json& a_result)
		{
			std::string reason;
			if (a_result.value("sceneMismatch", false)) {
				reason = "sceneMismatch";
			} else if (const json& degraded = a_result.value("degraded", json::array()); !degraded.empty()) {
				std::string list;
				for (const auto& d : degraded)
					list += (list.empty() ? "" : ", ") + d.get<std::string>();
				reason = "degraded: " + list;
			} else if (a_result.value("provider", std::string{}) == "native") {
				reason = "captured via the low-fidelity native fallback, not a registered provider";
			}
			a_result["inconclusive"] = !reason.empty();
			if (!reason.empty())
				a_result["inconclusiveReason"] = reason;
		}

		// Merges {ssim, threshold, passed, regions?} into a_result IN PLACE when a_args carries a
		// "golden" config -- a no-op (result unchanged) when it doesn't, so every existing caller
		// that never passes a golden sees no behavior change at all.
		void MaybeScoreAgainstGolden(json& a_result, const json& a_args, const fs::path& a_capturedPath)
		{
			if (!a_args.contains("golden") || !a_args["golden"].is_string() || a_args["golden"].get<std::string>().empty())
				return;
			fs::path goldenPath(a_args["golden"].get<std::string>());
			if (goldenPath.is_relative())
				goldenPath = GameRoot() / goldenPath;
			const Ssim::GoldenScore score = Ssim::ScoreAgainstGolden(a_capturedPath, goldenPath, a_args);
			if (!score.ok) {
				a_result["goldenError"] = score.error;
				return;
			}
			a_result["ssim"] = score.score;
			a_result["threshold"] = score.threshold;
			a_result["passed"] = score.passed;
			if (!score.regions.empty()) {
				json regions = json::array();
				for (const auto& r : score.regions)
					regions.push_back(json{ { "name", r.name }, { "ssim", r.score }, { "threshold", r.threshold }, { "passed", r.passed } });
				a_result["regions"] = std::move(regions);
			}
		}

		// ---- sidecar + events ----

		void WriteSidecar(const fs::path& a_imagePath, const json& a_result)
		{
			fs::path sidecar = a_imagePath;
			sidecar.replace_extension(".json");
			std::error_code ec;
			fs::create_directories(sidecar.parent_path(), ec);
			std::ofstream out(sidecar, std::ios::trunc);
			if (out)
				out << Dump(a_result, 2) << '\n';
			else
				logs::warn("devbench capture: could not write sidecar {}", sidecar.string());
		}

		void PublishSaved(const json& a_result)
		{
			if (g_events)
				g_events->Publish("capture.saved", a_result);
		}

		void PublishAbandoned(const std::string& a_requestId, const std::string& a_path,
			const json& a_args, const std::string& a_reason)
		{
			if (!g_events)
				return;
			g_events->Publish("capture.abandoned", json{
													   { "requestId", a_requestId },
													   { "path", a_path },
													   { "checkpointId", a_args.value("checkpointId", std::string{}) },
													   { "runId", a_args.value("runId", json(nullptr)) },
													   { "reason", a_reason },
												   });
		}

		// ---- provider readiness: capture.ready event, or a file-based fallback poll ----

		struct Ready
		{
			bool                ok = false;
			std::string         readyBy;  // "event" | "poll"
			std::string         error;
			std::uintmax_t      bytes = 0;
			std::optional<bool> uiExcluded;
			std::optional<int>  width, height;
		};

		Ready AwaitArtifact(std::uint64_t a_sinceSeq, const std::string& a_requestId,
			const fs::path& a_path, long a_timeoutMs, long a_pollMs)
		{
			Ready      ready;
			uint64_t   since = a_sinceSeq;
			const auto deadline = steady_clock::now() + milliseconds(a_timeoutMs);
			while (steady_clock::now() < deadline) {
				if (g_events) {
					for (const auto& ev : g_events->Since(since)) {
						since = ev.seq;
						if (ev.topic != "capture.ready")
							continue;
						if (ev.payload.value("requestId", std::string{}) != a_requestId)
							continue;
						if (!ev.payload.value("ok", false)) {
							ready.ok = false;
							ready.readyBy = "event";
							ready.error = ev.payload.value("error", std::string("provider reported failure"));
							return ready;
						}
						// A provider reporting ok:true is not proof the file is actually on disk
						// yet (event and write can race) — verify before trusting it, otherwise
						// fall through to the file-based fallback below instead of reporting a
						// false success.
						std::error_code ec;
						const auto      size = fs::file_size(a_path, ec);
						if (ec || size == 0)
							continue;
						ready.ok = true;
						ready.readyBy = "event";
						ready.bytes = size;
						if (ev.payload.contains("uiExcluded"))
							ready.uiExcluded = ev.payload.value("uiExcluded", false);
						if (ev.payload.contains("width"))
							ready.width = ev.payload.value("width", 0);
						if (ev.payload.contains("height"))
							ready.height = ev.payload.value("height", 0);
						return ready;
					}
				}
				// Fallback: the provider never emitted (or the event was evicted from the ring) —
				// resolve from the file itself so a working-but-degraded provider is still visible
				// rather than blocking the full timeout for nothing.
				std::error_code ec;
				if (fs::exists(a_path, ec) && IsWriterDone(a_path)) {
					const auto size1 = fs::file_size(a_path, ec);
					std::this_thread::sleep_for(milliseconds(a_pollMs));
					const auto size2 = fs::file_size(a_path, ec);
					if (size1 > 0 && size1 == size2) {
						ready.ok = true;
						ready.readyBy = "poll";
						ready.bytes = size2;
						return ready;
					}
				}
				std::this_thread::sleep_for(milliseconds(a_pollMs));
			}
			ready.ok = false;
			ready.readyBy = "poll";
			ready.error = "timed out waiting for the capture provider";
			return ready;
		}

		// ---- native fallback ----

		json Native(const json& a_args)
		{
			const auto        start = steady_clock::now();
			const std::string checkpointId = CheckpointIdOf(a_args);
			ValidatePathSegment("checkpointId", checkpointId);

			// Preflight: bAllowScreenShot can disable vanilla capture outright.
			const bool allowed = MainThread::RunAndWait([]() -> json {
				if (auto* ini = RE::INISettingCollection::GetSingleton()) {
					if (auto* s = ini->GetSetting("bAllowScreenShot:Display"))
						return json(s->GetBool());
				}
				return json(true);  // absent → assume allowed rather than block on a guess
			},
				milliseconds(1000))
			                         .get<bool>();
			if (!allowed)
				throw ToolError(409, "vanilla screenshots disabled (bAllowScreenShot:Display=0)");

			std::vector<fs::path> dirs;
			for (const auto& rel : g_captureScanDirs)
				dirs.push_back(rel.empty() ? GameRoot() : GameRoot() / rel);

			// Snapshot BEFORE queueing, so the post-queue scan can tell "new" from "pre-existing".
			auto                                         before = ScanDirs(dirs);
			std::unordered_map<std::string, ScannedFile> beforeByPath;
			for (auto& f : before)
				beforeByPath[f.path.string()] = f;

			const bool queued = MainThread::RunAndWait([]() -> json {
				auto* mc = RE::MenuControls::GetSingleton();
				return json(mc && mc->QueueScreenshot());
			},
				milliseconds(1000))
			                        .get<bool>();
			if (!queued)
				throw ToolError(409, "no ScreenshotHandler, or a shot is already queued");

			const long timeoutMs = a_args.value("timeoutMs", g_captureTimeoutMs);
			const long pollMs = a_args.value("pollMs", static_cast<long>(100));
			const auto deadline = steady_clock::now() + milliseconds(timeoutMs);

			fs::path found;
			while (steady_clock::now() < deadline && found.empty()) {
				for (const auto& f : ScanDirs(dirs)) {
					const std::string key = f.path.string();
					const auto        it = beforeByPath.find(key);
					// Three-way candidate rule: new path, OR changed size, OR newer mtime — mtime
					// compared per-file against ITS OWN prior snapshot, never against a wall-clock
					// t0 (the engine writes a fresh auto-incremented filename every time, so the
					// set-difference branch is primary and granularity-independent; the other two
					// are defence in depth).
					const bool isCandidate = it == beforeByPath.end() ||
					                         it->second.size != f.size ||
					                         f.mtime > it->second.mtime;
					if (!isCandidate)
						continue;
					if (f.size == 0 || !IsWriterDone(f.path))
						continue;
					found = f.path;
					break;
				}
				if (found.empty())
					std::this_thread::sleep_for(milliseconds(pollMs));
			}
			if (found.empty()) {
				std::string dirList;
				for (const auto& d : dirs)
					dirList += (dirList.empty() ? "" : ", ") + d.string();
				json abandoned = a_args;
				abandoned["checkpointId"] = checkpointId;
				PublishAbandoned("", "", abandoned, "timeout");
				throw ToolError(504, std::format("no new screenshot appeared within {}ms for checkpointId '{}' (scanned: {})", timeoutMs, checkpointId, dirList));
			}

			const std::string recording = a_args.value("recording", std::string("adhoc"));
			const std::string variant = a_args.value("variant", std::string("default"));
			std::string       stem = checkpointId;
			if (a_args.contains("repeat"))
				stem += "__r" + std::to_string(a_args.value("repeat", 0));
			const fs::path  capDir = CaptureDir(a_args);
			std::error_code ec;
			fs::create_directories(capDir, ec);
			const fs::path dest = capDir / (stem + found.extension().string());

			std::string copyErr;
			bool        cleanupFailed = false;
			if (!CopyWithRetry(found, dest, copyErr))
				throw ToolError(500, std::format("failed to copy captured screenshot: {}", copyErr));
			if (a_args.value("cleanup", false)) {
				std::string     rmErr;
				std::error_code rmEc;
				fs::remove(found, rmEc);
				if (rmEc)
					cleanupFailed = true;
			}

			const auto sceneStamp = ReadSceneStamp();
			json       degraded = json::array({ "nativeFallback", "formatFromIni", "hudNotSuppressed" });
			if (cleanupFailed)
				degraded.push_back("cleanupFailed");
			if (a_args.value("sceneMismatch", false))
				degraded.push_back("sceneMismatch");

			json result{
				{ "ok", true },
				{ "provider", "native" },
				{ "kind", "screenshot" },
				{ "path", GenericPath(dest) },
				{ "file", Utf8(dest.filename()) },
				{ "bytes", static_cast<std::uintmax_t>(fs::file_size(dest, ec)) },
				{ "checkpointId", checkpointId },
				{ "recording", recording },
				{ "variant", variant },
				{ "frame", game::CurrentFrame() },
				{ "epoch", static_cast<long long>(std::time(nullptr)) },
				{ "sceneMismatch", a_args.value("sceneMismatch", false) },
				{ "uiExcluded", false },
				{ "readyBy", "poll" },
				{ "captureElapsedMs", duration_cast<milliseconds>(steady_clock::now() - start).count() },
				{ "degraded", std::move(degraded) },
				{ "sourcePath", GenericPath(found) },
			};
			if (a_args.contains("runId"))
				result["runId"] = a_args["runId"];
			if (a_args.contains("repeat"))
				result["repeat"] = a_args["repeat"];
			for (const char* k : { "atMs", "resolvedAtMs", "resolvedIndex" })
				if (a_args.contains(k))
					result[k] = a_args[k];
			result.update(sceneStamp);
			ComputeInconclusive(result);
			MaybeScoreAgainstGolden(result, a_args, dest);
			AddPathInfo(result, dest, a_args.value("resolveRealPath", false));

			WriteSidecar(dest, result);
			PublishSaved(result);
			return result;
		}

		// ---- burst capture: a provider writes a PNG sequence; devbench validates, tracks the run and reports it ----

		struct BurstRun
		{
			std::uint64_t                           runId{ 0 };
			std::string                             requestId;
			std::string                             provider;
			std::string                             outputDir;
			std::string                             prefix;
			std::string                             manifestPath;
			int                                     count{ 0 };
			int                                     everyNFrames{ 1 };
			long                                    timeoutMs{ 0 };
			float                                   timeScale{ 1.0f };
			std::optional<int>                      fixedFps;
			std::optional<std::int64_t>             providerRunId;
			std::uint64_t                           sinceSeq{ 0 };
			steady_clock::time_point                started;
			std::optional<steady_clock::time_point> dispatched;
			CaptureBurstLogic::RunState             state;
		};

		std::mutex                        g_burstLock;
		std::map<std::uint64_t, BurstRun> g_bursts;
		std::uint64_t                     g_burstSeq = 0;
		constexpr std::uintmax_t          kMaxManifestBytes = 1u << 20;
		constexpr std::size_t             kMaxRememberedBursts = 32;

		long SinceDispatchMs(const BurstRun& a_run)
		{
			return a_run.dispatched ? static_cast<long>(duration_cast<milliseconds>(steady_clock::now() - *a_run.dispatched).count()) : 0;
		}

		void RefreshBurst(BurstRun& a_run)
		{
			if (g_events && a_run.state.state != CaptureBurstLogic::State::kDone && a_run.state.state != CaptureBurstLogic::State::kFailed) {
				for (const auto& ev : g_events->Since(a_run.sinceSeq)) {
					a_run.sinceSeq = ev.seq;
					CaptureBurstLogic::ApplyEvent(a_run.state, a_run.requestId, ev.topic, ev.payload);
				}
			}
			if (a_run.dispatched)
				CaptureBurstLogic::ApplyTimeout(a_run.state, SinceDispatchMs(a_run), a_run.timeoutMs);
		}

		bool BurstRunning(const BurstRun& a_run)
		{
			return a_run.state.state == CaptureBurstLogic::State::kRunning;
		}

		FixedStepLogic::Owner FixedStepOwner(const BurstRun& a_run)
		{
			return CaptureBurstLogic::FixedStepOwner(a_run.state.state, a_run.dispatched.has_value(), SinceDispatchMs(a_run), a_run.timeoutMs);
		}

		int CountWrittenFrames(const BurstRun& a_run)
		{
			int             written = 0;
			std::error_code ec;
			for (const auto& entry : fs::directory_iterator(a_run.outputDir, ec)) {
				if (CaptureBurstLogic::IsBurstFrame(entry.path().filename().string(), a_run.prefix, a_run.count))
					++written;
			}
			return written;
		}

		std::string ResolveBurstProvider(const std::string& a_kind)
		{
			if (a_kind == "native")
				throw ToolError(400, "capture burst needs a capture provider; the native fallback takes single frames only");
			if (a_kind != "auto") {
				if (!ToolExtensions::Find("capture", a_kind))
					throw ToolError(404, std::format("no capture provider registered under '{}'", a_kind));
				return a_kind;
			}
			const auto keys = ToolExtensions::Keys("capture");
			if (const auto chosen = CaptureBurstLogic::DefaultProvider(keys))
				return *chosen;
			if (keys.empty())
				throw ToolError(404, "no capture provider registered; a burst needs one (see inspect kind=registrants)");
			std::string names;
			for (const auto& k : keys)
				names += (names.empty() ? "" : ", ") + k;
			throw ToolError(400, std::format("multiple capture providers registered ({}) — pass an explicit kind", names));
		}

		json StartBurst(const json& a_args, const ToolContext& a_ctx)
		{
			std::string error;
			const auto  request = CaptureBurstLogic::ParseBurst(a_args, error);
			if (!request)
				throw ToolError(400, "capture burst: " + error);
			const std::string checkpointId = CheckpointIdOf(a_args);
			ValidatePathSegment("checkpointId", checkpointId);
			const std::string provider = ResolveBurstProvider(a_args.value("kind", std::string("auto")));
			auto              entry = ToolExtensions::Find("capture", provider);
			if (!entry)
				throw ToolError(404, std::format("no capture provider registered under '{}'", provider));

			const fs::path  outputDir = CaptureDir(a_args);
			std::error_code ec;
			fs::create_directories(outputDir, ec);
			if (ec)
				throw ToolError(500, std::format("capture burst: cannot create {}: {}", GenericPath(outputDir), ec.message()));
			const fs::path manifestPath = outputDir / (checkpointId + "_manifest.json");

			BurstRun run;
			run.requestId = std::format("{}#burst#{}", checkpointId, g_requestSeq.fetch_add(1, std::memory_order_relaxed));
			run.provider = provider;
			run.outputDir = GenericPath(outputDir);
			run.prefix = checkpointId;
			run.manifestPath = GenericPath(manifestPath);
			run.count = request->count;
			run.everyNFrames = request->everyNFrames;
			run.timeoutMs = request->timeoutMs;
			run.timeScale = TimeScaleControl::Effective();
			run.fixedFps = request->fixedFps;

			json providerArgs{
				{ "action", "burst" },
				{ "requestId", run.requestId },
				{ "outputDir", run.outputDir },
				{ "prefix", run.prefix },
				{ "manifestPath", run.manifestPath },
				{ "count", request->count },
				{ "everyNFrames", request->everyNFrames },
				{ "excludeUi", request->excludeUi },
				{ "format", "png" },
			};
			if (request->subrect)
				providerArgs["subrect"] = json{ { "x", request->subrect->x }, { "y", request->subrect->y }, { "w", request->subrect->w }, { "h", request->subrect->h } };

			// Reserve the slot before the provider is called, so a concurrent request sees this burst running.
			// The event snapshot is taken at the same point: a fast provider could publish its ready event first.
			std::uint64_t runId = 0;
			{
				const std::lock_guard lock(g_burstLock);
				for (auto& [id, other] : g_bursts) {
					RefreshBurst(other);
					if (BurstRunning(other))
						throw ToolError(409, std::format("burst {} is still running (capture action='status' runId={})", id, id));
				}
				run.sinceSeq = g_events ? g_events->HeadSeq() : 0;
				run.started = steady_clock::now();
				run.runId = runId = ++g_burstSeq;
				g_bursts.emplace(runId, run);
			}

			std::optional<std::int64_t> providerRunId;
			try {
				if (run.fixedFps) {
					FixedStep::Begin(*run.fixedFps, run.requestId, [runId] {
						const std::lock_guard lock(g_burstLock);
						const auto            found = g_bursts.find(runId);
						if (found == g_bursts.end())
							return FixedStepLogic::Owner::kAbandoned;
						RefreshBurst(found->second);
						return FixedStepOwner(found->second);
					});
				}
				{
					const std::lock_guard lock(g_burstLock);
					if (const auto found = g_bursts.find(runId); found != g_bursts.end())
						found->second.dispatched = steady_clock::now();
				}
				const json queued = entry->handler(providerArgs, a_ctx);
				if (queued.contains("error"))
					throw ToolError(502, queued.value("error", std::string("capture provider refused the burst")));
				if (queued.contains("runId") && queued["runId"].is_number_integer())
					providerRunId = queued["runId"].get<std::int64_t>();
			} catch (...) {
				FixedStep::Cancel(run.requestId);
				const std::lock_guard lock(g_burstLock);
				g_bursts.erase(runId);
				throw;
			}

			json out{
				{ "queued", true },
				{ "requestId", run.requestId },
				{ "provider", provider },
				{ "outputDir", run.outputDir },
				{ "prefix", run.prefix },
				{ "manifestPath", run.manifestPath },
				{ "count", run.count },
				{ "everyNFrames", run.everyNFrames },
				{ "timeoutMs", run.timeoutMs },
				{ "timeScale", run.timeScale },
			};
			if (run.fixedFps)
				out["fixedFps"] = *run.fixedFps;
			if (providerRunId)
				out["providerRunId"] = *providerRunId;
			out["runId"] = runId;
			const std::lock_guard lock(g_burstLock);
			if (const auto reserved = g_bursts.find(runId); reserved != g_bursts.end())
				reserved->second.providerRunId = providerRunId;
			while (g_bursts.size() > kMaxRememberedBursts) {
				const auto oldest = g_bursts.begin();
				if (BurstRunning(oldest->second))
					break;
				g_bursts.erase(oldest);
			}
			return out;
		}

		json ReadManifest(const BurstRun& a_run)
		{
			std::error_code ec;
			const auto      size = fs::file_size(a_run.state.manifestPath, ec);
			if (ec)
				return json{ { "manifestNote", "the provider reported a manifest path but no file is there" } };
			if (size > kMaxManifestBytes)
				return json{ { "manifestNote", "the manifest is larger than 1 MiB; read it from manifestPath" } };
			std::ifstream file(a_run.state.manifestPath, std::ios::binary);
			json          manifest = json::parse(file, nullptr, false);
			if (!manifest.is_object())
				return json{ { "manifestNote", "the manifest is not a JSON object; read it from manifestPath" } };
			manifest["timeScale"] = a_run.timeScale;
			if (a_run.fixedFps)
				manifest["fixedFps"] = *a_run.fixedFps;
			return json{ { "manifest", std::move(manifest) } };
		}

		json BurstStatus(const json& a_args)
		{
			const auto it = a_args.find("runId");
			if (it == a_args.end() || !it->is_number_integer() || it->get<std::int64_t>() < 1)
				throw ToolError(400, "capture status requires 'runId', the run a burst returned");
			BurstRun run;
			{
				const std::lock_guard lock(g_burstLock);
				const auto            found = g_bursts.find(it->get<std::uint64_t>());
				if (found == g_bursts.end())
					throw ToolError(404, std::format("no burst with runId {}", it->get<std::int64_t>()));
				RefreshBurst(found->second);
				run = found->second;
			}
			json out = CaptureBurstLogic::StatusJson(run.state);
			out["runId"] = run.runId;
			out["requestId"] = run.requestId;
			out["provider"] = run.provider;
			out["outputDir"] = run.outputDir;
			out["prefix"] = run.prefix;
			out["count"] = run.count;
			out["everyNFrames"] = run.everyNFrames;
			out["timeScale"] = run.timeScale;
			if (run.fixedFps) {
				out["fixedFps"] = *run.fixedFps;
				if (const auto outcome = FixedStep::OutcomeOf(run.requestId))
					out["fixedStep"] = std::string(FixedStepLogic::OutcomeName(*outcome, FixedStepOwner(run) == FixedStepLogic::Owner::kRunning));
			}
			if (run.providerRunId)
				out["providerRunId"] = *run.providerRunId;
			out["elapsedMs"] = duration_cast<milliseconds>(steady_clock::now() - run.started).count();
			if (BurstRunning(run))
				out["written"] = CountWrittenFrames(run);
			else if (run.state.state == CaptureBurstLogic::State::kDone && !run.state.manifestPath.empty())
				out.update(ReadManifest(run));
			return out;
		}

		// ---- provider dispatch ----

		json DispatchToProvider(const std::string& a_providerKey, const json& a_args, const ToolContext& a_ctx)
		{
			const auto start = steady_clock::now();
			auto       entry = ToolExtensions::Find("capture", a_providerKey);
			if (!entry)
				throw ToolError(404, std::format("no capture provider registered under '{}'", a_providerKey));

			const std::string checkpointId = CheckpointIdOf(a_args);
			ValidatePathSegment("checkpointId", checkpointId);
			const std::string recording = a_args.value("recording", std::string("adhoc"));
			const std::string variant = a_args.value("variant", std::string("default"));
			std::string       stem = checkpointId;
			if (a_args.contains("repeat"))
				stem += "__r" + std::to_string(a_args.value("repeat", 0));

			const fs::path  capDir = CaptureDir(a_args);
			std::error_code ec;
			fs::create_directories(capDir, ec);
			const fs::path outputPath = capDir / (stem + ".png");

			const std::string requestId = std::format("{}#{}#{}", checkpointId,
				a_args.value("runId", 0), g_requestSeq.fetch_add(1, std::memory_order_relaxed));

			json providerArgs = a_ctx.rawArgs ? *a_ctx.rawArgs : a_args;
			providerArgs["checkpointId"] = checkpointId;
			providerArgs["outputPath"] = GenericPath(outputPath);
			providerArgs["requestId"] = requestId;

			// Snapshot BEFORE invoking the provider — a fast provider could publish its
			// capture.ready event before an after-the-fact snapshot, causing a false timeout.
			const std::uint64_t sinceSeq = g_events ? g_events->HeadSeq() : 0;

			const json queued = entry->handler(providerArgs, a_ctx);
			if (queued.contains("error"))
				throw ToolError(502, queued.value("error", std::string("capture provider failed")));

			const long  timeoutMs = a_args.value("timeoutMs", g_captureTimeoutMs);
			const long  pollMs = a_args.value("pollMs", static_cast<long>(100));
			const Ready ready = AwaitArtifact(sinceSeq, requestId, outputPath, timeoutMs, pollMs);
			if (!ready.ok) {
				PublishAbandoned(requestId, GenericPath(outputPath), providerArgs, "timeout");
				throw ToolError(504, std::format("capture provider '{}' did not deliver: {}", a_providerKey, ready.error));
			}

			const auto sceneStamp = ReadSceneStamp();
			json       degraded = json::array();
			if (a_args.value("sceneMismatch", false))
				degraded.push_back("sceneMismatch");
			if (ready.uiExcluded.has_value() && !*ready.uiExcluded)
				degraded.push_back("uiIncluded");

			json result{
				{ "ok", true },
				{ "provider", a_providerKey },
				{ "kind", "screenshot" },
				{ "path", GenericPath(outputPath) },
				{ "file", Utf8(outputPath.filename()) },
				{ "bytes", ready.bytes },
				{ "checkpointId", checkpointId },
				{ "recording", recording },
				{ "variant", variant },
				{ "frame", game::CurrentFrame() },
				{ "epoch", static_cast<long long>(std::time(nullptr)) },
				{ "sceneMismatch", a_args.value("sceneMismatch", false) },
				{ "uiExcluded", ready.uiExcluded.value_or(false) },
				{ "readyBy", ready.readyBy },
				{ "captureElapsedMs", duration_cast<milliseconds>(steady_clock::now() - start).count() },
				{ "requestId", requestId },
				{ "degraded", std::move(degraded) },
			};
			if (ready.width)
				result["width"] = *ready.width;
			if (ready.height)
				result["height"] = *ready.height;
			if (a_args.contains("runId"))
				result["runId"] = a_args["runId"];
			if (a_args.contains("repeat"))
				result["repeat"] = a_args["repeat"];
			for (const char* k : { "atMs", "resolvedAtMs", "resolvedIndex" })
				if (a_args.contains(k))
					result[k] = a_args[k];
			result.update(sceneStamp);
			ComputeInconclusive(result);
			MaybeScoreAgainstGolden(result, a_args, outputPath);
			AddPathInfo(result, outputPath, a_args.value("resolveRealPath", false));

			WriteSidecar(outputPath, result);
			PublishSaved(result);
			return result;
		}
	}

	std::filesystem::path GameRoot()
	{
		wchar_t     buffer[MAX_PATH]{};
		const DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
		if (length == 0 || length >= MAX_PATH)
			return fs::current_path();
		return fs::path(buffer).parent_path();
	}

	std::filesystem::path CaptureDir(const json& a_args)
	{
		// ALWAYS absolute — this is what the provider contract promises callers ("outputPath —
		// absolute, forward-slash") and what a `capture` result's returned `path` must be too.
		// A relative path here silently resolves against the GAME's cwd on the caller's end,
		// not the caller's own — confirmed live as a real bug (an external tool's cwd rarely
		// matches the Skyrim install dir). `outDir` overrides the configured base; both are
		// resolved against GameRoot() when relative, absolute when already absolute.
		fs::path base = a_args.value("outDir", g_captureDir);
		if (base.is_relative())
			base = GameRoot() / base;
		const std::string recording = a_args.value("recording", std::string("adhoc"));
		const std::string variant = a_args.value("variant", std::string("default"));
		ValidatePathSegment("recording", recording);
		ValidatePathSegment("variant", variant);
		return base / recording / variant;
	}

	json ListScreenshots(const json& a_args)
	{
		std::vector<fs::path> dirs;
		if (const std::string dirArg = a_args.value("dir", std::string{}); !dirArg.empty()) {
			dirs.push_back(dirArg);
		} else {
			for (const auto& rel : g_captureScanDirs)
				dirs.push_back(rel.empty() ? GameRoot() : GameRoot() / rel);
		}
		auto files = ScanDirs(dirs);
		std::sort(files.begin(), files.end(), [](const ScannedFile& a, const ScannedFile& b) { return a.mtime > b.mtime; });

		const int limit = a_args.value("limit", 50);
		json      shots = json::array();
		for (std::size_t i = 0; i < files.size() && static_cast<int>(i) < limit; ++i) {
			const auto&     f = files[i];
			std::error_code ec;
			shots.push_back(json{
				{ "file", Utf8(f.path.filename()) },
				{ "path", GenericPath(f.path) },
				{ "bytes", f.size },
				// file_time_type's clock epoch is NOT the Unix epoch (e.g. 1601 on MSVC) --
				// clock_cast to system_clock first, or this reports a nonsense timestamp.
				{ "mtimeEpoch", duration_cast<seconds>(std::chrono::clock_cast<std::chrono::system_clock>(f.mtime).time_since_epoch()).count() },
			});
		}
		json dirList = json::array();
		for (const auto& d : dirs)
			dirList.push_back(GenericPath(d));
		return json{
			{ "dirs", std::move(dirList) },
			{ "count", static_cast<int>(files.size()) },
			{ "returned", static_cast<int>(shots.size()) },
			{ "truncated", static_cast<int>(files.size()) > static_cast<int>(shots.size()) },
			{ "screenshots", std::move(shots) },
		};
	}

	json Handle(const json& a_args, const ToolContext& a_ctx)
	{
		const std::string kind = a_args.value("kind", std::string("auto"));

		if (kind == "providers") {
			json keys = json::array();
			for (const auto& k : ToolExtensions::Keys("capture"))
				keys.push_back(k);
			return json{ { "providers", std::move(keys) } };
		}

		if (kind == "extensions") {
			json out = json::array();
			for (const auto& k : ToolExtensions::Keys("capture")) {
				json e{ { "kind", k } };
				if (auto entry = ToolExtensions::Find("capture", k))
					e["descriptor"] = entry->descriptor;
				out.push_back(std::move(e));
			}
			return json{ { "extensions", std::move(out) } };
		}

		RejectMisnamedArgs(a_args);

		std::string action = a_args.value("action", std::string("capture"));
		if (action == "screenshot")
			action = "capture";
		if (action == "status")
			return BurstStatus(a_args);
		if (action == "burst")
			return StartBurst(a_args, a_ctx);
		if (action != "capture")
			throw ToolError(400, std::format("unknown action '{}' (capture|burst|status)", action));

		// Past the discovery kinds a capture may actually run. It has to be taken at the speed its
		// golden was, so a scaled game is refused rather than producing an incomparable image.
		std::optional<Capturing> capturing;
		{
			// Atomic with TimeScaleControl::Set's own check (same mutex), so a concurrent
			// setTimeScale can't slip a non-normal scale past this check, or vice versa.
			std::lock_guard admissionLock(TimeScaleControl::AdmissionMutex());
			const float     effective = TimeScaleControl::Effective();
			if (!a_args.value("allowTimeScale", false) &&
				std::fabs(effective - static_cast<float>(TimeScaleControl::kNormalScale)) > TimeScaleControl::kEffectiveTolerance)
				throw ToolError(409, std::format("capture blocked: the game is running at time scale {} — restore scale 1 (game setTimeScale), or pass allowTimeScale:true", effective));
			capturing.emplace();
		}

		if (kind == "native")
			return Native(a_args);

		if (kind == "auto") {
			const auto keys = ToolExtensions::Keys("capture");
			if (const auto chosen = CaptureBurstLogic::DefaultProvider(keys))
				return DispatchToProvider(*chosen, a_args, a_ctx);
			if (keys.empty()) {
				if (a_args.value("allowNative", false))
					return Native(a_args);
				throw ToolError(404,
					"no capture provider registered; install one (see inspect kind=registrants), "
					"or pass kind='native' / allowNative:true for the low-fidelity vanilla fallback "
					"(NOT comparable against provider-authored goldens)");
			}
			std::string names;
			for (const auto& k : keys)
				names += (names.empty() ? "" : ", ") + k;
			throw ToolError(400, std::format("multiple capture providers registered ({}) — pass an explicit kind", names));
		}

		// A named provider.
		return DispatchToProvider(kind, a_args, a_ctx);
	}

	bool InFlight()
	{
		if (g_inFlight.load(std::memory_order_acquire) > 0)
			return true;
		const std::lock_guard lock(g_burstLock);
		return std::ranges::any_of(g_bursts, [](auto& a_entry) {
			RefreshBurst(a_entry.second);
			return BurstRunning(a_entry.second);
		});
	}

	ToolDescriptor BuildCaptureDescriptor()
	{
		ToolDescriptor d;
		d.name = "capture";
		d.description =
			"Capture a frame (screenshot) and return its file path plus correlation metadata. "
			"kind='auto' (default) picks the sole registered capture provider (a mod that "
			"registered under the C-ABI RegisterToolExtension(\"capture\", <key>, …) — see inspect "
			"kind=registrants) or, among several, the only one not keyed '<name>.native'; zero registered providers is a 404 UNLESS allowNative=true, and an "
			"ambiguous set is a 400 naming them (never silently guessed). kind='native' forces the "
			"low-fidelity vanilla fallback (main-thread MenuControls::QueueScreenshot() + a "
			"directory poll — no path control, no completion signal beyond polling, format fixed by "
			"the user's .ini, may include open UI) — NOT comparable against a provider-authored "
			"golden image. kind='providers' lists registered provider keys; kind='extensions' lists "
			"them with descriptors. The request names the file with 'checkpointId' (not 'id'); "
			"'cleanup':true (native only; not 'deleteSource') deletes the game's own screenshot after "
			"the copy. The result's 'path' is where the GAME sees the file. 'usvfsLoaded' says a usvfs "
			"module (Mod Organizer 2's virtual file system) is loaded, so that path may land elsewhere "
			"on disk; 'resolveRealPath':true adds 'realPath', the file handle's final path (advisory: a "
			"failed lookup never fails the capture), and 'pathNote' explains when neither settles it "
			"(set captureDir or outDir outside the game folder). Optional 'golden' compares the capture against a reference image "
			"via SSIM and adds {ssim, threshold, passed} to the result (or 'regions' for independent "
			"per-region scores, {name,ssim,threshold,passed} each, overall 'passed' is AND across "
			"all — see record{action:'replay'}'s 'goldens' arg, the normal way this gets set for a "
			"checkpoint). Every result also carries {inconclusive, inconclusiveReason?} — true when "
			"sceneMismatch, any 'degraded' entry, or a native-fallback capture means 'passed' (if "
			"present) should NOT be trusted as a real verdict; always check this before acting on "
			"'passed'. This is devbench's fast single-checkpoint verdict; batch/corpus regression "
			"across many recordings stays in tests/http/visual.py. "
			"action='burst' takes a frame-locked sequence of PNGs through the registered provider "
			"(never the native fallback): 'count' (1..240) frames, one every 'everyNFrames' presented "
			"engine frames (default 1), named <checkpointId>_0000.png and so on under the capture "
			"directory (recording/variant, or 'outDir'), optional 'subrect' {x,y,w,h} in 0..1 UV and "
			"'excludeUi' (default true); 'scale' is refused. It returns at once with { queued, runId, "
			"requestId, outputDir, prefix, manifestPath, timeoutMs, timeScale } and is not refused at a "
			"non-1 time scale, which is how hair and cloth motion is slowed for it; only one burst runs "
			"at a time (409), and game setTimeScale is refused while it does. action='status' with "
			"'runId' reports { state (running | done | failed | timeout), captured, written, dropped, "
			"width, height, uiExcluded, elapsedMs }; while running 'written' counts the files so far, "
			"and when done the provider's manifest is inlined under 'manifest' with the burst's "
			"'timeScale' added: { frames:[{index, file, gameFrame, gameTimeMs, wallMs}], dropped:[…], "
			"… }. Frames the provider could not keep up with are dropped and counted, never waited "
			"for. gameTimeMs is the provider's accumulated engine frame delta, which may not follow "
			"the time scale; check it before using it for playback speed. A burst that has not "
			"finished within timeoutMs (default 5 s plus 500 ms per presented frame) reports "
			"timeout, and a ready event that arrives later still turns it to done. 'fixedFps' (20..240) "
			"advances game time by exactly 1/fixedFps per frame for the burst, whatever the frame takes "
			"to render (the engine's own fixed-timestep clamp, as iFPSClamp sets it), so two runs land "
			"on the same game moments; the clamp it replaced is put back when the burst ends, unless "
			"something else rewrote it first. A burst that times out keeps the step for as long again in case the provider "
			"is still capturing. status reports 'fixedStep' (holding | restoring | restored | abandoned: the provider "
			"had still not finished, so the step was put back and any later frames are not fixed | lost: a load or "
			"another mod changed the clamp mid-burst, so later frames are not fixed).";
		d.readOnly = false;
		json kinds = json::array({ "auto", "native", "providers", "extensions" });
		for (const auto& k : ToolExtensions::Keys("capture"))
			kinds.push_back(k);
		d.inputSchema = json{
			{ "type", "object" },
			{ "properties", json{
								{ "kind", json{ { "type", "string" }, { "enum", kinds }, { "description", "auto (default) | native | providers | extensions | a registered provider key" } } },
								{ "action", json{ { "type", "string" }, { "enum", json::array({ "capture", "screenshot", "burst", "status" }) }, { "description", "capture (default, one frame) | burst (a PNG sequence through the provider) | status (a burst's progress, by runId)" } } },
								{ "count", json{ { "type", "integer" }, { "minimum", 1 }, { "maximum", 240 }, { "description", "burst: frames to capture (required)" } } },
								{ "everyNFrames", json{ { "type", "integer" }, { "minimum", 1 }, { "maximum", 600 }, { "description", "burst: capture every Nth presented engine frame (default 1); not game time, so it does not follow the time scale" } } },
								{ "fixedFps", json{ { "type", "integer" }, { "minimum", CaptureBurstLogic::kMinFixedFps }, { "maximum", CaptureBurstLogic::kMaxFixedFps }, { "description", "burst: advance game time by exactly 1/fixedFps per frame while it runs, so runs line up frame for frame (default: the game's normal variable step)" } } },
								{ "runId", json{ { "type", "integer" }, { "description", "status: the runId a burst returned" } } },
								{ "checkpointId", json{ { "type", "string" }, { "description", "file stem and correlation key (default shot_<epoch ms>_<n>; use the returned checkpointId or path); a burst's frames are <checkpointId>_NNNN.png" } } },
								{ "recording", json{ { "type", "string" }, { "description", "recording file stem, for correlation (default 'adhoc')" } } },
								{ "variant", json{ { "type", "string" }, { "description", "variant under test, for correlation (default 'default')" } } },
								{ "allowNative", json{ { "type", "boolean" }, { "description", "permit kind=auto to fall back to the vanilla path when no provider is registered (default false)" } } },
								{ "allowTimeScale", json{ { "type", "boolean" }, { "description", "capture anyway while the game's time scale is not 1 (default false; a scaled frame is not comparable to a golden taken at normal speed)" } } },
								{ "excludeUi", json{ { "type", "boolean" }, { "description", "request a pre-UI capture source; native cannot honor this (default true)" } } },
								{ "outDir", json{ { "type", "string" }, { "description", "override the capture bundle directory" } } },
								{ "timeoutMs", json{ { "type", "integer" }, { "description", "how long to wait for the capture to be ready (default 8000)" } } },
								{ "pollMs", json{ { "type", "integer" }, { "description", "poll interval while waiting (default 100)" } } },
								{ "subrect", json{ { "type", "object" }, { "description", "optional {x,y,w,h} in 0..1 UV — provider-only, native ignores it" } } },
								{ "cleanup", json{ { "type", "boolean" }, { "description", "native only: delete the game's source screenshot after copying (default false)" } } },
								{ "resolveRealPath", json{ { "type", "boolean" }, { "description", "also look up the written file's final on-disk path from its handle and add it as 'realPath' (advisory; default false)" } } },
								{ "golden", json{ { "type", "string" }, { "description", "path to a reference image to SSIM-compare this capture against (absolute, or relative to the game root); adds {ssim,threshold,passed} to the result" } } },
								{ "threshold", json{ { "type", "number" }, { "description", "golden: SSIM >= threshold passes (default 0.98)" } } },
								{ "regions", json{ { "type", "array" }, { "description", "golden: optional [{name,x,y,w,h,threshold?}] in 0..1 UV — score independent regions instead of the whole frame; overall passed is AND across all" } } },
							} },
		};
		ToolExtensions::MergeExtensionArgs(d.name, d.inputSchema);  // a provider gets the full args
		return d;
	}

	void SetEvents(EventBus* a_events)
	{
		g_events = a_events;
	}

	void SetDefaults(const Config& a_cfg)
	{
		g_captureDir = a_cfg.captureDir;
		g_captureScanDirs = a_cfg.captureScanDirs;
		g_captureTimeoutMs = a_cfg.captureTimeoutMs;
		g_captureSettleMs = a_cfg.captureSettleMs;
	}
}
