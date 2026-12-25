// ps2recomp: peer-to-peer UDP through the game server ("relay"), so online matches work behind
// any NAT/router and with several instances on one PC.
//
// The NBA Street V3 server hands every player a virtual address in 10.200.0.0/16 instead of its
// real IP. UDP the PS2 sends to such an address is wrapped and sent to the server's relay port,
// which forwards it to the other player's relay socket; packets coming back are delivered to the
// PS2 as if they came straight from the peer's virtual address.
//
//   client -> server  "NBR1" dstIP[4] srcPort[2] dstPort[2] mac[6] payload
//   server -> client  "NBR1" srcIP[4] srcPort[2] dstPort[2] payload
//   client -> server  "NBRH" mac[6]          (hello/keepalive: tells the server where we are)
//
// PS2X_NET_RELAY=0 disables it; PS2X_NET_RELAY_PORT (default 21003) is the server's UDP port.

#pragma once

#include "DEV9/Sessions/BaseSession.h"
#include "DEV9/PacketReader/MAC_Address.h"

#include <chrono>
#include <optional>

#ifdef _WIN32
#include "common/RedtapeWindows.h"
#include <winsock2.h>
#elif defined(__POSIX__)
#include <netinet/in.h>
#ifndef INVALID_SOCKET
#define INVALID_SOCKET -1
#endif
#endif

namespace Sessions
{
	class UDP_Relay : public BaseSession
	{
	public:
		// The virtual peer range handed out by the server.
		static bool IsRelayAddress(const PacketReader::IP::IP_Address& ip) { return ip.bytes[0] == 10 && ip.bytes[1] == 200; }
		static bool Enabled();

		UDP_Relay(ConnectionKey parKey, PacketReader::IP::IP_Address parAdapterIP, PacketReader::MAC_Address parMac);
		~UDP_Relay() override;

		bool Init();
		bool SendTo(const PacketReader::IP::IP_Address& dest, u16 srcPort, u16 dstPort, const u8* data, int length);

		std::optional<ReceivedPayload> Recv() override;
		bool Send(PacketReader::IP::IP_Payload* payload) override; // unused: use SendTo
		void Reset() override {}

	private:
		void SendHello();

#ifdef _WIN32
		SOCKET client = INVALID_SOCKET;
#elif defined(__POSIX__)
		int client = INVALID_SOCKET;
#endif
		sockaddr_in server{};
		PacketReader::MAC_Address mac;
		std::chrono::steady_clock::time_point lastHello{};
	};
} // namespace Sessions
