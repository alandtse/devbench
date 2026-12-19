#include "test_framework.h"

#include "core/RequestGuardLogic.h"

#include <string>
#include <vector>

using namespace dvb::RequestGuardLogic;

TEST_CASE("a loopback host is localhost, 127.0.0.1 or [::1], with or without a port")
{
	CHECK(IsLoopbackHost("127.0.0.1"));
	CHECK(IsLoopbackHost("127.0.0.1:8931"));
	CHECK(IsLoopbackHost("localhost:8920"));
	CHECK(IsLoopbackHost("LocalHost"));
	CHECK(IsLoopbackHost("[::1]:8931"));
	CHECK(IsLoopbackHost("[::1]"));
	CHECK(!IsLoopbackHost("evil.example:8931"));
	CHECK(!IsLoopbackHost("localhost.evil.example"));
	CHECK(!IsLoopbackHost("127.0.0.1.evil.example"));
	CHECK(!IsLoopbackHost("127.0.0.1:"));
	CHECK(!IsLoopbackHost("127.0.0.1:89a"));
	CHECK(!IsLoopbackHost("[::1"));
	CHECK(!IsLoopbackHost("[::2]:8931"));
	CHECK(!IsLoopbackHost(""));
}

TEST_CASE("a request is refused for a foreign Host or any unlisted Origin, and answered without either")
{
	const std::vector<std::string> allowed{ "http://localhost:5173" };

	CHECK(Refusal(std::nullopt, std::nullopt, {}).empty());
	CHECK(Refusal("127.0.0.1:8931", std::nullopt, {}).empty());
	CHECK(Refusal("127.0.0.1:8931", "http://LocalHost:5173", allowed).empty());
	CHECK(!Refusal("127.0.0.1:8931", "http://localhost:5173", {}).empty());
	CHECK(!Refusal("127.0.0.1:8931", "http://localhost:3000", allowed).empty());
	CHECK(!Refusal("127.0.0.1:8931", "https://evil.example", allowed).empty());
	CHECK(!Refusal("127.0.0.1:8931", "null", allowed).empty());
	CHECK(!Refusal("rebound.evil.example:8931", std::nullopt, allowed).empty());
}
