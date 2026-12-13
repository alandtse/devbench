#include "core/Server.h"

#include "core/Host.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/McpAdapter.h"
#include "core/RequestGuardLogic.h"
#include "core/RestAdapter.h"

#include <httplib.h>
#include <mcp_server.h>

#include <winsock2.h>
#include <ws2tcpip.h>

#include <shellapi.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace
{
	std::atomic<int> g_boundPort{ 0 };

	// httplib gives each connection one worker for its whole life, idle keep-alive waits and
	// /mcp event streams included, and queues new connections without limit when all are busy.
	// Its default pool (cores - 1, at least 8) is held by a dozen polling bridges alone, so a new
	// connection's first answer then waits seconds.
	constexpr std::size_t kHttpWorkers = 64;
	// Seconds an idle kept-alive connection holds its worker. A loopback reconnect costs under a
	// millisecond, so a short wait only frees workers sooner; httplib's default is 5.
	constexpr time_t kKeepAliveSeconds = 2;

	// Process-wide registry pointer so dvb::RunTool can invoke tools from the in-game menu (a
	// separate render-thread TU) without a Server reference. Atomic: written on the SKSE thread
	// (Start/Stop), read on the render thread (RunTool). Set/cleared by Server::Start/Stop.
	std::atomic<dvb::ToolRegistry*> g_registry{ nullptr };

	// Throttle for ListRecordingsCached: a menu redraws every frame, and listing fully parses every
	// recording file, so cache the result and refresh at most ~once/second (or on invalidation).
	std::mutex                            g_recCacheMtx;
	dvb::json                             g_recCache;
	std::chrono::steady_clock::time_point g_recCacheAt{};
	bool                                  g_recCacheValid = false;

	// True if 127.0.0.1:port can be bound (i.e. it's free). WSAStartup is ref-counted,
	// so pairing it with WSACleanup here is safe whether or not winsock is already up.
	bool PortAvailable(const std::string& a_host, int a_port)
	{
		WSADATA      wsa;
		const bool   started = ::WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
		bool         available = true;
		const SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (s != INVALID_SOCKET) {
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_port = ::htons(static_cast<u_short>(a_port));
			::inet_pton(AF_INET, a_host.c_str(), &addr.sin_addr);
			available = ::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
			::closesocket(s);
		}
		if (started)
			::WSACleanup();
		return available;
	}

	// %LOCALAPPDATA% survives a VFS mod manager's Data virtualization (MO2's overwrite folder
	// swallows writes to Data/SKSE/Plugins/devbench); per-game subfolder since SE and VR run
	// concurrently on separate ports.
	std::optional<std::filesystem::path> ExternalStateDir()
	{
		wchar_t    buf[MAX_PATH]{};
		const auto n = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf)));
		if (n == 0 || n >= std::size(buf))
			return std::nullopt;
		return std::filesystem::path(buf) / "devbench" / (dvb::host::Get().game == "skyrim" ? (dvb::host::Get().vr ? "vr" : "se") : (dvb::host::Get().game + (dvb::host::Get().vr ? "vr" : "")));
	}

	// Publish the actually-bound port so fixed-URL clients can discover a non-default
	// choice (when auto-iteration moved off the configured port).
	void WriteRuntimeInfo(int a_port)
	{
		const std::string payload = "{\"port\":" + std::to_string(a_port) + "}\n";
		std::error_code   ec;
		std::filesystem::create_directories(dvb::host::DataDir(), ec);
		if (std::ofstream f(dvb::host::DataDir() / "runtime.json", std::ios::trunc); f)
			f << payload;
		if (auto dir = ExternalStateDir()) {
			std::filesystem::create_directories(*dir, ec);
			if (std::ofstream f(*dir / "runtime.json", std::ios::trunc); f)
				f << payload;
		}
	}

	// Mirror of GET /api/tools's mcp_bridge block onto disk, for a caller who found devbench
	// via its files rather than a live REST call (e.g. reading the install directory directly).
	void WriteBridgeInfo()
	{
		const std::string payload = dvb::BridgeDiscoveryInfo().dump(2) + "\n";
		if (std::ofstream f(dvb::host::DataDir() / "mcp-bridge.json", std::ios::trunc); f)
			f << payload;
		if (auto dir = ExternalStateDir()) {
			std::error_code ec;
			std::filesystem::create_directories(*dir, ec);
			if (std::ofstream f(*dir / "mcp-bridge.json", std::ios::trunc); f)
				f << payload;
		}
	}
}

namespace dvb
{
	Server::Server(std::string a_host, int a_port) :
		m_host(std::move(a_host)), m_port(a_port)
	{}

	Server::~Server()
	{
		Stop();
	}

	bool Server::Start()
	{
		if (m_mcp)
			return true;

		// Find a free port starting at the configured one (a second instance or an
		// occupied port just moves to the next). The bound port is written to
		// runtime.json so fixed-URL clients can discover a non-default choice.
		constexpr int kMaxTries = 16;
		int           chosen = m_port;
		for (int i = 0; i < kMaxTries; ++i) {
			if (PortAvailable(m_host, m_port + i)) {
				chosen = m_port + i;
				break;
			}
		}

		// This cpp-mcp revision takes a configuration struct (host/port are no
		// longer positional ctor args).
		mcp::server::configuration cfg;
		cfg.host = m_host;
		cfg.port = chosen;
		cfg.name = "devbench";
		cfg.version = host::Get().version;

		m_mcp = std::make_unique<mcp::server>(cfg);
		m_mcp->set_server_info(cfg.name, cfg.version);
		// tools.listChanged: tools are added at runtime (cross-plugin consumers register kinds/menus),
		// so advertise the capability and emit notifications/tools/list_changed when the set changes —
		// a client that connected before a mod (or the game) finished loading then refreshes its list.
		m_mcp->set_capabilities(json{ { "tools", json{ { "listChanged", true } } }, { "logging", json::object() } });

		// MCP tools + notifications.
		m_mcpAdapter = std::make_unique<McpAdapter>(m_registry, m_events, *m_mcp);
		m_mcpAdapter->Wire();

		// REST facade on the same httplib server (constructed in mcp::server's ctor,
		// so http() is valid here; cpp-mcp adds its own routes during start()).
		m_restAdapter = std::make_unique<RestAdapter>(m_registry, m_events);
		if (auto* http = m_mcp->http()) {
			// httplib's default 5s read timeout applies even to a bodyless POST (no
			// Content-Length/chunked header) — it waits for a body that will never come
			// before giving up with an empty 400. Shorten this so that mistake fails fast
			// instead of stalling; GET /api/health is the real fix for liveness checks.
			http->set_read_timeout(2, 0);
			http->new_task_queue = [] { return new httplib::ThreadPool(kHttpWorkers); };
			http->set_keep_alive_timeout(kKeepAliveSeconds);
			// Runs before every route, cpp-mcp's included: its CORS preflight answer allows any
			// origin, so without this a web page could drive /mcp and read the replies.
			http->set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
				const auto header = [&req](const char* a_name) -> std::optional<std::string> {
					if (!req.has_header(a_name))
						return std::nullopt;
					return req.get_header_value(a_name);
				};
				const auto host = header("Host");
				const auto origin = header("Origin");
				const auto refusal = RequestGuardLogic::Refusal(host, origin, m_allowedOrigins);
				if (refusal.empty())
					return httplib::Server::HandlerResponse::Unhandled;
				dlog::warn("devbench: refused {} {}: {}", req.method, req.path, refusal);
				res.status = 403;
				res.set_content(json{ { "error", refusal }, { "code", 403 } }.dump(), "application/json");
				return httplib::Server::HandlerResponse::Handled;
			});
			m_restAdapter->Mount(*http);
		} else
			dlog::warn("devbench: cpp-mcp http() returned null; REST facade unavailable");

		// Publish the chosen port before start() spawns the listener, so a health/inspect
		// hit racing startup reads the right port rather than 0.
		g_boundPort.store(chosen);
		g_registry.store(&m_registry);        // reachable by dvb::RunTool (the in-game menu) while up
		const bool ok = m_mcp->start(false);  // non-blocking; spawns the listener thread
		if (ok) {
			WriteRuntimeInfo(chosen);
			WriteBridgeInfo();
			if (chosen != m_port)
				dlog::info("devbench: configured port {} busy → bound {}", m_port, chosen);
		} else {
			// Tear down the constructed-but-not-listening members: the `if (m_mcp)` guard at
			// the top treats a non-null m_mcp as "already started", so leaving them set would
			// make a later Start() return true without a live listener. Reset the port too, or
			// it would advertise a live bridge for a server that never came up.
			g_boundPort.store(0);
			g_registry.store(nullptr);
			m_restAdapter.reset();
			m_mcpAdapter.reset();
			m_mcp.reset();
		}
		dlog::info("devbench: server on {}:{} — {}", m_host, chosen, ok ? "listening (mcp + rest)" : "FAILED to start");
		return ok;
	}

	void Server::Stop()
	{
		if (m_mcp) {
			m_mcp->stop();
			m_mcp.reset();
		}
		m_restAdapter.reset();
		m_mcpAdapter.reset();
		g_boundPort.store(0);
		g_registry.store(nullptr);
	}

	bool Server::Running() const
	{
		return m_mcp && m_mcp->is_running();
	}

	int BoundPort()
	{
		return g_boundPort.load();
	}

	void SetProcessRegistry(ToolRegistry* a_registry)
	{
		g_registry.store(a_registry);
	}

	json RunTool(const std::string& a_name, const json& a_args)
	{
		// Load once: a concurrent Stop() must not null the pointer between the check and the call.
		ToolRegistry* registry = g_registry.load();
		if (!registry)
			return json{ { "error", "devbench server not running" }, { "code", 503 } };
		ToolContext ctx{ "ui" };
		ctx.internal = true;  // menu-driven; don't log each call
		const ToolResult r = registry->Invoke(a_name, a_args, ctx);
		return r.ok ? r.value : json{ { "error", r.errorMessage }, { "code", r.errorCode } };
	}

	json ListRecordingsCached()
	{
		using namespace std::chrono;
		std::lock_guard lock(g_recCacheMtx);
		if (const auto now = steady_clock::now(); !g_recCacheValid || now - g_recCacheAt > seconds(1)) {
			g_recCache = RunTool("recordings", json{ { "action", "list" } });
			g_recCacheAt = now;
			g_recCacheValid = true;
		}
		return g_recCache;
	}

	void InvalidateRecordingsCache()
	{
		std::lock_guard lock(g_recCacheMtx);
		g_recCacheValid = false;  // next ListRecordingsCached() re-parses
	}

	void OpenRecordingsFolder()
	{
		const std::string dir = ListRecordingsCached().value("dir", std::string{});
		if (dir.empty())
			return;
		std::error_code             ec;
		const std::filesystem::path abs = std::filesystem::absolute(dir, ec);
		::ShellExecuteW(nullptr, L"open", abs.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}

	void OpenRecordingFile(const std::string& a_file)
	{
		const std::string dir = ListRecordingsCached().value("dir", std::string{});
		if (dir.empty() || a_file.empty())
			return;
		std::error_code             ec;
		const std::filesystem::path abs = std::filesystem::absolute(std::filesystem::path(dir) / a_file, ec);
		const std::wstring          args = L"/select,\"" + abs.wstring() + L"\"";
		::ShellExecuteW(nullptr, nullptr, L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
	}

	std::string ExecutableName()
	{
		char        path[MAX_PATH]{};
		const DWORD len = ::GetModuleFileNameA(nullptr, path, MAX_PATH);
		if (len == 0 || len == MAX_PATH)
			return {};
		return std::filesystem::path(path).filename().string();
	}

	json InstanceIdentity()
	{
		// pid/exe/vr are constant for the process lifetime — compute once. /api/health is
		// polled frequently, so avoid a GetModuleFileNameA + path + string alloc per call;
		// only the bound port (an atomic) is read live.
		static const int         pid = static_cast<int>(::GetCurrentProcessId());
		static const std::string exe = ExecutableName();
		static const bool        vr = host::Get().vr;
		// `game` and `extender` are new in the multi-game core: a client attached to several
		// running games needs more than a port to tell Skyrim from Fallout.
		return json{ { "pid", pid }, { "port", BoundPort() }, { "exe", exe }, { "vr", vr },
			{ "game", host::Get().game }, { "extender", host::Get().extender } };
	}

	json BridgeDiscoveryInfo()
	{
		// The bridge's --game value for this instance (bridge/src/runtime.ts GAMES).
		const auto& id = host::Get();
		std::string game;
		if (id.game == "skyrim")
			game = id.vr ? "vr" : "se";
		else if (id.game == "fallout4")
			game = id.vr ? "fo4vr" : "fo4";
		else
			return json{ { "supported", false }, { "reason", "The stdio bridge does not know this game yet; use the native MCP or REST endpoint." } };
		std::error_code   ec;
		const auto        exe = std::filesystem::absolute(host::DataDir() / "devbench-bridge.exe", ec);
		const std::string exePath = Utf8(exe);
		const std::string name = "devbench-" + game;
		json              result{
			{ "exePath", exePath },
			{ "args", json::array({ "--game", game }) },
			{ "mcpJsonSnippet",
				json{ { "mcpServers", json{ { name, json{ { "command", exePath }, { "args", json::array({ "--game", game }) } } } } } } },
			{ "installCommand", std::format("\"{}\" setup --game {}", exePath, game) },
			{ "note",
				"Add mcpJsonSnippet to your MCP client's config (e.g. .mcp.json), or run installCommand "
				"to print the same thing — devbench never edits your client config itself. Under a VFS mod "
				"manager (MO2, …), exePath is only reachable by processes launched through that manager's "
				"virtual filesystem -- an MCP client spawning the bridge directly needs a real, on-disk copy "
				"instead (extract devbench-bridge.exe from the release archive). runtime.json and this file "
				"are also mirrored to externalStateDir, which isn't virtualized, for exactly that reason." },
		};
		if (auto dir = ExternalStateDir())
			result["externalStateDir"] = Utf8(*dir);
		// Only the Skyrim release archive ships the exe beside the plugin, so say whether
		// the path above is real rather than hand out a snippet that cannot start. Test the
		// path, not exePath: that is UTF-8, which Windows would read in the ANSI codepage.
		result["exeFound"] = std::filesystem::exists(exe, ec);
		if (!result["exeFound"].get<bool>())
			result["exeNote"] =
				"devbench-bridge.exe is not at exePath. It is one exe for every game: copy it there from "
				"a devbench release archive, or build it from the repo's bridge/ folder (npm run compile), "
				"and point `command` at wherever it lives.";
		return result;
	}
}
