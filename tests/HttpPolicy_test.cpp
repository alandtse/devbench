#include "test_framework.h"

#include "core/HttpPolicy.h"

#include <httplib.h>

#include <thread>

namespace
{
	/// Sends a_request on one connection and returns everything the server answers.
	std::string Exchange(int a_port, const std::string& a_request)
	{
		const auto  sock = ::socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(static_cast<u_short>(a_port));
		::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
		std::string answer;
		if (::connect(sock, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
			::send(sock, a_request.data(), static_cast<int>(a_request.size()), 0);
			char buffer[4096];
			for (int got; (got = ::recv(sock, buffer, sizeof(buffer), 0)) > 0;)
				answer.append(buffer, static_cast<std::size_t>(got));
		}
		::closesocket(sock);
		return answer;
	}
}

TEST_CASE("an unread body is not served as the connection's next request")
{
	httplib::Server server;
	int             served = 0;
	server.set_pre_routing_handler([](const httplib::Request& req, httplib::Response& res) {
		if (!req.has_header("Origin"))
			return httplib::Server::HandlerResponse::Unhandled;
		res.status = 403;
		return httplib::Server::HandlerResponse::Handled;
	});
	server.Get("/run", [&served](const httplib::Request&, httplib::Response& res) {
		++served;
		res.set_content("ran", "text/plain");
	});
	dvb::ServeOneRequestPerConnection(server);
	const int   port = server.bind_to_any_port("127.0.0.1");
	std::thread listener([&server] { server.listen_after_bind(); });
	server.wait_until_ready();

	const std::string smuggled = "GET /run HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
	// httplib reads a request through a 4096-byte buffer and drops what is left in it, so the
	// smuggled request starts where that buffer ends
	constexpr std::size_t kReadBuffer = 4096;
	const auto            head = [](std::size_t a_length) {
		return "POST /run HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: http://evil.example\r\nContent-Length: " +
		       std::to_string(a_length) + "\r\n\r\n";
	};
	const std::size_t padding = kReadBuffer - head(kReadBuffer).size();
	const auto        refused = Exchange(port, head(padding + smuggled.size()) + std::string(padding, 'x') + smuggled);
	server.stop();
	listener.join();

	CHECK(served == 0);
	CHECK(refused.find("ran") == std::string::npos);
}
