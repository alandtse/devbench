#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>

// Which HTTP requests the server answers. It listens on 127.0.0.1 with no auth, so a
// web page the user has open could reach it: a cross-origin POST needs no preflight to
// land, and DNS rebinding makes an attacker's domain resolve to 127.0.0.1. A page's
// request carries an Origin or a non-loopback Host header; local tools (the bridge,
// curl, PowerShell, Python) send a loopback Host and no Origin.

namespace dvb::RequestGuardLogic
{
	bool IsLoopbackHost(std::string_view a_host);

	std::string Refusal(std::optional<std::string_view> a_host, std::optional<std::string_view> a_origin,
		std::span<const std::string> a_allowedOrigins);
}
