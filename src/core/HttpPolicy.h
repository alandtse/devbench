#pragma once

namespace dvb
{
	/// One request per connection: after a refusal or a malformed request httplib leaves the
	/// body unread and would serve it as the next request, with headers a web page chose.
	template <class Server>
	void ServeOneRequestPerConnection(Server& a_server)
	{
		a_server.set_keep_alive_max_count(1);
	}
}
