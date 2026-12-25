// ps2recomp: P2P UDP relay through the game server (see UDP_Relay.h).

#include <bit>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <cstdio>

#include "common/Console.h"

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#elif defined(__POSIX__)
#define SOCKET_ERROR -1
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "UDP_Relay.h"
#include "DEV9/PacketReader/IP/UDP/UDP_Packet.h"
#include "DEV9/PacketReader/Payload.h"
#if defined(__EMSCRIPTEN__)
#include "../../../web_sockets.h" // sockets over the page's WebSocket relay
#endif

using namespace PacketReader;
using namespace PacketReader::IP;
using namespace PacketReader::IP::UDP;

namespace Sessions
{
	namespace
	{
		constexpr int kDataHeader = 4 + 4 + 2 + 2 + 6; // client -> server
		constexpr int kRecvHeader = 4 + 4 + 2 + 2;     // server -> client

		u16 readBE16(const u8* p) { return static_cast<u16>((p[0] << 8) | p[1]); }
		std::string HexPreview(const u8* p, int length)
		{
			std::string out;
			char hex[4];
			for (int i = 0; i < length && i < 32; ++i)
			{
				std::snprintf(hex, sizeof(hex), "%02x", p[i]);
				out += hex;
			}
			return out;
		}
		int LastSocketError()
		{
#ifdef _WIN32
			return WSAGetLastError();
#elif defined(__POSIX__)
			return errno;
#endif
		}
		void writeBE16(u8* p, u16 v)
		{
			p[0] = static_cast<u8>(v >> 8);
			p[1] = static_cast<u8>(v);
		}
	} // namespace

	bool UDP_Relay::Enabled()
	{
		static const bool enabled = [] {
			const char* relay = std::getenv("PS2X_NET_RELAY");
			if (relay && *relay == '0')
				return false;
			const char* server = std::getenv("PS2X_NET_SERVER");
			return server && *server;
		}();
		return enabled;
	}

	UDP_Relay::UDP_Relay(ConnectionKey parKey, IP_Address parAdapterIP, MAC_Address parMac)
		: BaseSession(parKey, parAdapterIP)
		, mac(parMac)
	{
	}

	bool UDP_Relay::Init()
	{
		const char* host = std::getenv("PS2X_NET_SERVER");
		const char* portText = std::getenv("PS2X_NET_RELAY_PORT");
		const int port = portText && *portText ? std::atoi(portText) : 21003;

		server.sin_family = AF_INET;
		server.sin_port = htons(static_cast<u16>(port));
		if (inet_pton(AF_INET, host, &server.sin_addr) != 1)
		{
			// A host name: resolve it once.
			addrinfo hints{};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_DGRAM;
			addrinfo* result = nullptr;
			if (getaddrinfo(host, nullptr, &hints, &result) != 0 || !result)
			{
				Console.Error("DEV9: Relay: cannot resolve server %s", host);
				return false;
			}
			server.sin_addr = reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr;
			freeaddrinfo(result);
		}

		client = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (client == INVALID_SOCKET)
		{
			Console.Error("DEV9: Relay: socket failed (%d)", LastSocketError());
			return false;
		}
#ifdef _WIN32
		u_long nonBlocking = 1;
		ioctlsocket(client, FIONBIO, &nonBlocking);
		// Windows reports an ICMP "port unreachable" (server not up yet) as WSAECONNRESET on the
		// next recv; turn that off so the relay just keeps trying.
		BOOL newBehavior = FALSE;
		DWORD bytesReturned = 0;
		WSAIoctl(client, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &newBehavior, sizeof(newBehavior), nullptr, 0, &bytesReturned, nullptr, nullptr);
#elif defined(__POSIX__)
		// An unconnected UDP socket does not report ICMP errors on POSIX, so no SIO_UDP_CONNRESET.
		fcntl(client, F_SETFL, fcntl(client, F_GETFL, 0) | O_NONBLOCK);
#endif

		char text[32];
		inet_ntop(AF_INET, &server.sin_addr, text, sizeof(text));
		Console.WriteLn("DEV9: Relay: peer traffic to 10.200.x.x goes through %s:%d (MAC %02x:%02x:%02x:%02x:%02x:%02x)",
			text, port, mac.bytes[0], mac.bytes[1], mac.bytes[2], mac.bytes[3], mac.bytes[4], mac.bytes[5]);
		SendHello();
		return true;
	}

	void UDP_Relay::SendHello()
	{
		u8 packet[10];
		std::memcpy(packet, "NBRH", 4);
		std::memcpy(packet + 4, mac.bytes, 6);
		sendto(client, reinterpret_cast<const char*>(packet), sizeof(packet), 0, reinterpret_cast<const sockaddr*>(&server), sizeof(server));
		lastHello = std::chrono::steady_clock::now();
	}

	bool UDP_Relay::SendTo(const IP_Address& dest, u16 srcPort, u16 dstPort, const u8* data, int length)
	{
		if (client == INVALID_SOCKET || length < 0 || length > 65000)
			return false;
		std::unique_ptr<u8[]> packet = std::make_unique<u8[]>(kDataHeader + length);
		std::memcpy(packet.get(), "NBR1", 4);
		std::memcpy(packet.get() + 4, dest.bytes, 4);
		writeBE16(packet.get() + 8, srcPort);
		writeBE16(packet.get() + 10, dstPort);
		std::memcpy(packet.get() + 12, mac.bytes, 6);
		if (length)
			std::memcpy(packet.get() + kDataHeader, data, length);
		const int ret = sendto(client, reinterpret_cast<const char*>(packet.get()), kDataHeader + length, 0,
			reinterpret_cast<const sockaddr*>(&server), sizeof(server));
		static int s_sendLogs = 0;
		if (s_sendLogs++ < 30)
			Console.WriteLn("DEV9: Relay: send %d.%d.%d.%d:%u <- :%u (%d bytes) %s", dest.bytes[0], dest.bytes[1], dest.bytes[2], dest.bytes[3], dstPort, srcPort, length, HexPreview(data, length).c_str());
		if (ret == SOCKET_ERROR)
		{
			Console.Error("DEV9: Relay: send error %d", LastSocketError());
			return false;
		}
		return true;
	}

	std::optional<ReceivedPayload> UDP_Relay::Recv()
	{
		if (client == INVALID_SOCKET)
			return std::nullopt;
		if (std::chrono::steady_clock::now() - lastHello > std::chrono::seconds(5))
			SendHello();

		u8 buffer[65536];
		sockaddr_in from{};
#ifdef _WIN32
		int fromLen = sizeof(from);
#elif defined(__POSIX__)
		socklen_t fromLen = sizeof(from);
#endif
		const int ret = recvfrom(client, reinterpret_cast<char*>(buffer), sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
		if (ret == SOCKET_ERROR || ret < kRecvHeader || std::memcmp(buffer, "NBR1", 4) != 0)
			return std::nullopt;

		IP_Address source;
		std::memcpy(source.bytes, buffer + 4, 4);
		const int length = ret - kRecvHeader;
		PayloadData* data = new PayloadData(length);
		if (length)
			std::memcpy(data->data.get(), buffer + kRecvHeader, length);
		static int s_recvLogs = 0;
		if (s_recvLogs++ < 30)
			Console.WriteLn("DEV9: Relay: recv from %d.%d.%d.%d:%u -> :%u (%d bytes) %s", source.bytes[0], source.bytes[1], source.bytes[2], source.bytes[3], readBE16(buffer + 8), readBE16(buffer + 10), length, HexPreview(buffer + kRecvHeader, length).c_str());
		std::unique_ptr<UDP_Packet> udp = std::make_unique<UDP_Packet>(data);
		udp->sourcePort = readBE16(buffer + 8);
		udp->destinationPort = readBE16(buffer + 10);
		return ReceivedPayload{source, std::move(udp)};
	}

	bool UDP_Relay::Send(IP_Payload* payload)
	{
		(void)payload;
		return false;
	}

	UDP_Relay::~UDP_Relay()
	{
		if (client != INVALID_SOCKET)
#ifdef _WIN32
			closesocket(client);
#elif defined(__POSIX__)
			::close(client);
#endif
		client = INVALID_SOCKET;
	}
} // namespace Sessions
