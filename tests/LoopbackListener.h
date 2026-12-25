#pragma once

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>
#include <algorithm>
#include <climits>
#include <cstdint>
#include <string_view>

namespace TestSupport
{
#ifdef _WIN32
	using Socket = SOCKET;
	inline constexpr Socket kInvalidSocket = INVALID_SOCKET;
	inline auto close_socket(Socket socket) -> void { closesocket(socket); }
#else
	using Socket = int;
	inline constexpr Socket kInvalidSocket = -1;
	inline auto close_socket(Socket socket) -> void { ::close(socket); }
#endif

	inline auto send_response(Socket client, std::string_view response) -> void
	{
		while (!response.empty())
		{
			const auto count = static_cast<int>(std::min<size_t>(response.size(), INT_MAX));
#ifdef MSG_NOSIGNAL
			const auto sent = ::send(client, response.data(), count, MSG_NOSIGNAL);
#else
			const auto sent = ::send(client, response.data(), count, 0);
#endif
			if (sent <= 0)
			{
				return;
			}
			response.remove_prefix(static_cast<size_t>(sent));
		}
	}

	class LoopbackListener
	{
	public:
		LoopbackListener(void)
		{
#ifdef _WIN32
			WSADATA data{};
			EXPECT_EQ(WSAStartup(MAKEWORD(2, 2), &data), 0);
#endif
			socket_ = ::socket(AF_INET, SOCK_STREAM, 0);
			EXPECT_NE(socket_, kInvalidSocket);
			sockaddr_in address{};
			address.sin_family = AF_INET;
			address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			EXPECT_EQ(::bind(socket_, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
			EXPECT_EQ(::listen(socket_, 8), 0);
#ifdef _WIN32
			int length = sizeof(address);
#else
			socklen_t length = sizeof(address);
#endif
			EXPECT_EQ(::getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length), 0);
			port_ = ntohs(address.sin_port);
		}
		LoopbackListener(const LoopbackListener&) = delete;
		auto operator=(const LoopbackListener&) -> LoopbackListener& = delete;
		~LoopbackListener(void)
		{
			close();
#ifdef _WIN32
			WSACleanup();
#endif
		}

		auto port(void) const -> uint16_t { return port_; }
		auto close(void) -> void
		{
			if (socket_ != kInvalidSocket)
			{
				close_socket(socket_);
				socket_ = kInvalidSocket;
			}
		}
		auto next(void) const -> Socket
		{
			pollfd descriptor{ socket_, POLLIN, 0 };
#ifdef _WIN32
			const auto ready = WSAPoll(&descriptor, 1, 50);
#else
			const auto ready = ::poll(&descriptor, 1, 50);
#endif
			if (ready <= 0 || !(descriptor.revents & POLLIN))
			{
				return kInvalidSocket;
			}
			const auto client = ::accept(socket_, nullptr, nullptr);
			if (client == kInvalidSocket)
			{
				return kInvalidSocket;
			}
#ifdef _WIN32
			DWORD timeout = 2000;
			::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
			timeval timeout{ 2, 0 };
			::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#ifdef __APPLE__
			int no_sigpipe = 1;
			::setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif
#endif
			return client;
		}

	private:
		Socket socket_{ kInvalidSocket };
		uint16_t port_{ 0 };
	};
}
