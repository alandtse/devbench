-- devbench — SKSE MCP/REST host (general mod-dev test bench)

-- minimum xmake version
set_xmakever("2.8.2")

-- commonlibsse-ng options
set_config("rex_ini", true)
set_config("skse_xbyak", true)

-- includes
includes("lib/commonlibsse-ng")
includes("xmake/cpp-mcp.lua")

-- project
set_project("devbench")
set_license("GPL-3.0")

local version = "1.46.0"
local ver = version:split("%.")
set_version(version)

-- defaults
set_languages("c++23")
set_warnings("allextra")

-- policies
set_policy("package.requires_lock", true)

-- build modes
add_rules("mode.debug", "mode.releasedbg")
set_defaultmode("releasedbg")
add_rules("plugin.vsxmake.autoupdate")

-- packages
add_requires("nlohmann_json")
-- Decode-only image loading for the `capture` tool's native SSIM comparison (two already-
-- captured PNGs -> pixel buffers). Same single-header library Open Shaders already vendors
-- for its own screenshot encode/decode -- no new dependency ecosystem, just the one everyone
-- adjacent to this already uses.
add_requires("stb")

-- Local package repo: pins the optional SMF3 client API header (single header, pulled at build
-- time, runtime GetProcAddress — inert when SMF is not installed). See xmake-pkgs/.
add_repositories("devbench-pkgs xmake-pkgs")
add_requires("skse-menu-framework-api 3.7.0")
add_repositories("embed-licenses https://github.com/alandtse/embed-licenses.git v0.2.2")
add_requires("embed-licenses")
-- FUCK: an alternative in-game menu + keybind framework. Header-only client API (runtime
-- GetProcAddress on FUCK.dll — inert when absent). Its header pulls in the real imgui.h for
-- types and references CSimpleIniA, so its UI target needs imgui + simpleini.
add_requires("fuck-api 1.0.0")
add_requires("imgui")
add_requires("simpleini")

-- The SMF-hosted in-game menu lives in its own PCH-free static lib: the SMF client header's
-- cimgui-style typedefs cannot coexist with the real imgui.h the main target's PCH pulls in.
target("devbench-UI")
set_kind("static")
set_warnings("all")
add_deps("commonlibsse-ng")
add_packages("skse-menu-framework-api", "nlohmann_json", "embed-licenses")
add_defines("_SILENCE_CXX17_CODECVT_HEADER_DEPRECATION_WARNING") -- SMF header uses std::wstring_convert
add_defines("UNICODE", "_UNICODE", "_WINSOCKAPI_")
-- MSVC's default execution charset is the system codepage, not UTF-8; without this,
-- non-ASCII bytes in string literals (e.g. em dashes in UI tooltip text) get mangled.
add_cxflags("/utf-8", { force = true })
add_files("src/platform/skyrim/RecordingsMenu.cpp")
add_includedirs("src", "src/platform/skyrim")
target_end()

-- The FUCK-hosted in-game menu also lives in its own PCH-free static lib: FUCK_API.h pulls in the
-- real imgui.h, which cannot coexist with SMF's cimgui ImGuiMCP (devbench-UI) or the main PCH.
target("devbench-UI-fuck")
set_kind("static")
set_warnings("all")
add_deps("commonlibsse-ng")
add_packages("fuck-api", "imgui", "simpleini", "nlohmann_json")
add_defines("UNICODE", "_UNICODE", "_WINSOCKAPI_")
add_cxflags("/utf-8", { force = true }) -- see devbench-UI's identical flag for why
add_files("src/platform/skyrim/RecordingsMenuFuck.cpp")
add_includedirs("src", "src/platform/skyrim")
target_end()

-- target
target("devbench")
add_deps("commonlibsse-ng", "cpp-mcp", "devbench-UI", "devbench-UI-fuck")
add_packages("nlohmann_json", "stb", "embed-licenses")
add_rules("@embed-licenses/embed", {
    bundled = { "lib/commonlibsse-ng", "lib/commonlibsse-ng/extern/*", "lib/cpp-mcp", "licenses/*" },
    -- xbyak names its license COPYRIGHT, which the rule does not find; licenses/xbyak holds it.
    exclude = { "xbyak" },
})

-- DLL output name
set_basename("devbench")

-- ensure winsock2 (pulled in by cpp-mcp/httplib) wins over the legacy winsock
-- that <Windows.h> would otherwise include via CommonLib.
add_defines("_WINSOCKAPI_")

-- see devbench-UI's identical flag for why (this target's own sources carry the same
-- non-ASCII string literals, e.g. Server.cpp's log lines and mcp_bridge_setup's note).
add_cxflags("/utf-8", { force = true })

-- generate PDB (releasedbg handles /Zi; /DEBUG tells the linker to emit it)
add_shflags("/DEBUG", { force = true })

-- version config vars
set_configvar("VERSION_MAJOR", tonumber(ver[1]))
set_configvar("VERSION_MINOR", tonumber(ver[2]))
set_configvar("VERSION_PATCH", tonumber(ver[3]))
set_configvar("VERSION_STRING", version)

-- commonlibsse-ng plugin (auto-generates the SKSE plugin declaration)
add_rules("commonlibsse-ng.plugin", {
    name = "devbench",
    author = "alandtse",
    description = "MCP + REST test bench host for Skyrim mod development",
})

-- sources. The layout is src/core (game-agnostic) + src/platform/<game>; the
-- recursive glob picks both up, and the Fallout platform is excluded because it
-- includes F4SE headers this target does not have.
add_files("src/**.cpp")
remove_files("src/platform/fallout4/**.cpp")
-- RecordingsMenu.cpp is SMF/cimgui and PCH-free — it belongs only to devbench-UI. The glob above
-- would otherwise also compile it here with the real-imgui PCH, which conflicts.
remove_files("src/platform/skyrim/RecordingsMenu.cpp")
-- RecordingsMenuFuck.cpp is FUCK/real-imgui and PCH-free — it belongs only to devbench-UI-fuck.
remove_files("src/platform/skyrim/RecordingsMenuFuck.cpp")
add_headerfiles("src/**.h")
-- "src" resolves core/... includes; "src/platform/skyrim" lets the Skyrim sources
-- keep including their siblings unqualified.
add_includedirs("src", "src/platform/skyrim")
-- Public C-ABI consumer header (DevBenchAPI.h). The companion DevBenchAPI.cpp is
-- consumer-only and intentionally NOT globbed into this target.
add_includedirs("include")
add_headerfiles("include/*.h")
set_pcxxheader("src/platform/skyrim/pch.h")
add_configfiles("src/Version.h.in")
-- Version.h is generated into the build config-files dir; put it on the include
-- path so sources (main.cpp, Server.cpp) can #include "Version.h".
set_configdir("$(builddir)/.gens/devbench/$(plat)/$(arch)/$(mode)")
add_includedirs("$(builddir)/.gens/devbench/$(plat)/$(arch)/$(mode)")

-- auto deploy: set SkyrimPluginTargets to one or more game Data paths separated by ';'
after_build(function(target)
    local deploy_dirs = os.getenv("SkyrimPluginTargets")
    if not deploy_dirs then
        return
    end
    local dll = target:targetfile()
    local pdb = target:symbolfile()
    for _, dir in ipairs(deploy_dirs:split(";")) do
        dir = dir:trim()
        if dir ~= "" then
            local dest = path.join(dir, "SKSE", "Plugins")
            os.mkdir(dest)
            os.cp(dll, dest)
            if os.isfile(pdb) then
                os.cp(pdb, dest)
            end
        end
    end
end)

-- Host-independent unit tests. Compiles only the pure-logic production TUs
-- (ToolRegistry) and header-only seams (McpContent) against a no-op `logs` stub
-- (tests/pch.h), so it builds and runs on CI WITHOUT CommonLibSSE-NG/SKSE or a
-- running game. Not built by default (`xmake` / `xmake build devbench` skip it);
-- build with `xmake build devbench-tests`, run with `xmake run devbench-tests`.
target("devbench-tests")
set_kind("binary")
set_default(false)
set_languages("c++23")
add_packages("nlohmann_json", "stb")
-- "include" is on the path for src/core/HostApi.cpp's DevBenchAPI.h, added below.
-- "src/platform/skyrim" is for GameClock_test's header-only GameClock/TimeScaleControl logic.
add_includedirs("src", "src/platform/skyrim", "include")
-- header-only httplib, for HttpPolicy_test
add_includedirs("lib/cpp-mcp/common")
add_syslinks("ws2_32")
add_files("tests/*.cpp")
add_files("src/core/ToolRegistry.cpp") -- exercised directly; pure logic, no game deps
add_files("src/core/Ssim.cpp") -- exercised directly; pure logic, no game deps
add_files("src/core/gfx/Format.cpp") -- the DXGI decoder + the NaN blind-spot regression
-- The render-target readback, run against a WARP (software) D3D11 device that every Windows
-- install has: no GPU, no game. Readback_test.cpp supplies the gfx::Device()/Context() seam.
add_files("src/core/gfx/Capture.cpp")
add_syslinks("d3d11")
add_files("src/core/tools/Memory.cpp") -- SEH-guarded reads + the RTTI identity check nodes relies on
add_files("src/core/Host.cpp", "src/core/Log.cpp") -- the platform seam, stubbed by tests/pch.h
-- Also compiled here as an INVARIANT CHECK (beyond what HostApi_test exercises):
-- this target links neither SKSE nor F4SE, so if HostApi.cpp (the cross-plugin C-ABI
-- provider) or the DevBenchAPI.h it includes ever regains a script-extender
-- dependency, this build breaks instead of quietly re-coupling the core to Skyrim.
-- That coupling is what the multigame split removed, and its return would otherwise
-- be invisible: both real plugin targets have an extender on the include path via
-- their PCH, so both would keep compiling.
add_files("src/core/HostApi.cpp", "src/core/ToolExtensions.cpp")
add_files("src/core/KeyboardInputState.cpp") -- key resolution + lease ownership; pure logic
add_files("src/core/KeyboardInput.cpp") -- the keyboard device; KeyboardInput_test.cpp supplies the kbhost seam
add_files("src/core/VRInputState.cpp") -- atomic tracked-set validation/encoding; pure logic
add_files("src/core/ConsoleCaptureLogic.cpp") -- console capture slicing + line sampler; pure logic
add_files("src/core/HeldLightsLogic.cpp") -- held-light search coverage and counts; pure logic
add_files("src/core/PapyrusDefaults.cpp") -- declared optional-parameter defaults for papyrus call; pure logic
add_files("src/core/CameraOrbitLogic.cpp") -- camera orbit admission, baseline and restoration; pure logic
add_files("src/core/CameraFrameLogic.cpp") -- camera frame pose math; pure logic
add_files("src/core/ScreenBoundsLogic.cpp") -- where a box lands on the picture; pure logic
add_files("src/core/PrologueScan.cpp") -- relocatable-prologue check for the console print hook; pure logic
add_files("src/core/DifficultyLogic.cpp") -- difficulty level names and parsing; pure logic
add_files("src/core/ActorIdleLogic.cpp") -- looping-idle replay gap and due check; pure logic
add_files("src/core/CaptureBurstLogic.cpp") -- burst capture request validation and provider event folding; pure logic
add_files("src/core/ReachLogic.cpp") -- reach solver, request parsing and frame building; pure logic
add_files("src/core/PoseLogic.cpp") -- pose request parsing, ready pose, tracking-to-world map and move frames; pure logic
add_files("src/core/HandednessLogic.cpp") -- logical hand names and the wand-swap check; pure logic
add_files("src/core/FormSearchLogic.cpp") -- form search matching, head part types and armor slot masks; pure logic
add_files("src/core/HavokAnimationLogic.cpp") -- animation duration and track counts from a Havok packfile; pure logic
add_files("src/core/PluginHeaderLogic.cpp") -- author, description and masters from a plugin's TES4 record; pure logic
add_files("src/core/SavePluginsLogic.cpp") -- the plugin list stored in a Skyrim or Fallout 4 save; pure logic
add_files("src/core/FilesLogic.cpp") -- the files tool's relative paths, globs and base64; pure logic
add_files("src/core/RequestGuardLogic.cpp") -- which Origin and Host headers the server answers; pure logic
add_files("src/core/InspectLogic.cpp") -- lights scope/budget/ordering and the handsReady predicate; pure logic
add_files("src/core/ReplayTrajectory.cpp") -- pose keyframe sampling/interpolation; pure logic
add_files("src/core/RecordingActivity.cpp") -- activity contract + input/trajectory interleave; pure logic
add_files("src/core/DrawStatsLogic.cpp")
add_files("src/core/Notices.cpp") -- notice board; pure logic
add_files("src/core/GfxLogic.cpp") -- gfx path splitting and array index check; pure logic
add_files("src/core/MenuEntriesLogic.cpp") -- menu entry matching; pure logic
add_files("src/core/MapLogic.cpp") -- map tool argument validation; pure logic
add_files("src/core/RunStatusLogic.cpp") -- run-status transcript compaction; pure logic
add_files("src/core/NodeRecordingLogic.cpp") -- node-name list validation for record nodes; pure logic
add_files("src/core/FixedStepLogic.cpp") -- fixed-step clamp value and hold/restore decision; pure logic
add_files("src/core/ProbeLogic.cpp") -- frame probe ring, csv/json export and argument checks; pure logic
add_files("src/core/Probe.cpp") -- probe registry and recorder; its platform tick is stubbed by the null engage seam
add_files("src/core/RayCastLogic.cpp") -- ray cast request validation and reply shape; pure logic
add_files("src/core/CoverageLogic.cpp") -- which triangles of a view are nearest the camera; pure logic
add_files("src/core/ViewAssetsLogic.cpp") -- view asset request reading and reply shaping; pure logic
add_files("src/core/SceneBudgetLogic.cpp") -- scene budget slots, scope/sort parsing and cross-check compare; pure logic
add_headerfiles("tests/*.h")
set_pcxxheader("tests/pch.h")
add_defines("_WINSOCKAPI_")
-- /EHsc: the suite asserts on thrown exceptions (CHECK_THROWS). /utf-8 matches
-- the main target so the shared nlohmann_json headers parse identically.
add_cxflags("/utf-8", "/EHsc", { force = true })
target_end()
