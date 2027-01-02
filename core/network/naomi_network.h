/*
	Copyright 2022 flyinghead

	This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
 */
#pragma once
#include "types.h"
#include "net_platform.h"
#include "miniupnp.h"
#include "cfg/option.h"
#include "emulator.h"
#include "oslib/oslib.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <future>
#include <vector>

class NaomiNetwork
{
public:
	class Exception : public FlycastException
	{
	public:
		Exception(const std::string& reason) : FlycastException(reason) {}
	};

	~NaomiNetwork() { shutdown(); }

	std::future<bool> startNetworkAsync()
	{
		networkStopping = false;
		_startNow = false;
		return std::async(std::launch::async, [this] {
			ThreadName _("NaomiNetwork-start");
			bool res = startNetwork();
			emu.setNetworkState(res);
			return res;
		});
	}

	void shutdown()
	{
		enableNetworkBroadcast(false);
		emu.setNetworkState(false);
		if (sock != INVALID_SOCKET)
		{
			closesocket(sock);
			sock = INVALID_SOCKET;
		}
	}

	// Starting the link: a cabinet only hears from the one before it in the ring.
	// So each one tells the next how many cabinets in a row are ready, itself included.
	void sendReady(u16 cabinets)
	{
		Packet packet(Ready);
		packet.ring.cabinets = cabinets;
		send(&nextPeer, &packet, packet.size());
	}

	// How many cabinets in a row before this one are ready
	int getReady()
	{
		poll();
		return readyBefore;
	}

	void clearReady()
	{
		poll();
		readyBefore = 0;
	}

	// Once all are ready, their first data goes round the ring. cabinets: how many have their data in it
	void sendFirstData(const u8 *data, u32 size, u16 cabinets)
	{
		verify(size < sizeof(Packet::ring.payload));
		Packet packet(FirstData);
		packet.ring.cabinets = cabinets;
		memcpy(packet.ring.payload, data, size);
		send(&nextPeer, &packet, packet.size(size));
	}

	// Copies the first data if some has arrived. Returns how many cabinets have sent theirs so far
	int receiveFirstData(u8 *data, u32 size)
	{
		poll();
		memcpy(data, firstData.data(), std::min<size_t>(size, firstData.size()));
		firstData.clear();
		return firstDataCabinets;
	}

	// Forget the last link. firstNumber: the number of the new link's first packet
	void restartLink(u16 firstNumber)
	{
		received.clear();
		sent.clear();
		nextNumber = firstNumber;
		acceptAnyNumber = false;
		firstData.clear();
		firstDataCabinets = 0;
	}

	// Returns the packets strictly in order
	bool receive(u8 *data, u32 size, u16 *packetNumber)
	{
		poll();
		auto it = std::find_if(received.begin(), received.end(), [this](const DataPacket& p) { return p.number == nextNumber; });
		if (it == received.end())
			return false;

		memcpy(data, it->data.data(), std::min(size, (u32)it->data.size()));
		*packetNumber = nextNumber++;
		received.erase(it);

		return true;
	}

	// The next packet isn't coming: go on with the oldest one received, or else with the next one to arrive
	void skipMissing()
	{
		if (received.empty())
		{
			acceptAnyNumber = true;
			return;
		}
		auto it = std::min_element(received.begin(), received.end(), [this](const DataPacket& a, const DataPacket& b) {
			return (u16)(a.number - nextNumber) < (u16)(b.number - nextNumber);
		});
		nextNumber = it->number;
	}

	// Send the last packets again, in case the next cabinet missed one. It ignores those it already has
	void resend()
	{
		for (const DataPacket& p : sent)
			sendData(p);
	}

	void send(u8 *data, u32 size, u16 packetNumber)
	{
		verify(size < sizeof(Packet::data.payload));
		sent.push_back({ packetNumber, std::vector<u8>(data, data + size) });
		// The next cabinet can't be further behind than this
		while (sent.size() > (size_t)slotCount)
			sent.pop_front();
		sendData(sent.back());
	}

	int getSlotCount() const { return slotCount; }
	int getSlotId() const { return slotId; }
	void startNow() {
		if (config::ActAsServer)
			_startNow = true;
	}
	void setMaxSlots(int maxSlots, bool satelliteSupported) {
		this->maxSlots = maxSlots;
		this->satelliteSupported = satelliteSupported;
	}

private:
	enum PacketType : u16 {
		SyncReq,
		SyncReply,
		Start,
		Data,
		Ack,
		NAck,
		Ready,
		FirstData
	};

	// Cabinets can only link if they all have the same. Raise it when the packets change
	static constexpr u16 LINK_VERSION = 1;
	// "FC". A request without it comes from an older Flycast
	static constexpr u16 REQUEST_MAGIC = 0x4346;
	// The floating point rules. Cabinets use the newest that all of them know
	static constexpr u16 FPU_LEGACY = 0;	// FpuMode::NetplayLegacy
	static constexpr u16 FPU_NEWEST = FPU_LEGACY;	// the newest that this Flycast knows

	enum NackReason : u16 {
		Refused,
		OtherVersion
	};

	#pragma pack(push, 1)
	struct Packet
	{
		Packet(PacketType type = SyncReq) : type(type) {}

		PacketType type;
		union {
			struct {
				u16 nodeId;
				u16 nextNodePort;
				u32 nextNodeIp;
			} sync;
			struct {
				u16 magic;
				u16 linkVersion;
				u16 newestFpu;	// the newest rules this cabinet knows
			} request;
			struct {
				u16 nodeCount;
				u16 fpu;	// the rules all cabinets use. Only FPU_LEGACY exists, so nobody reads it yet
			} start;
			struct {
				NackReason reason;
			} nack;
			struct {
				u16 packetNumber;
				u8 payload[0x4000];
			} data;
			struct {
				u16 cabinets;
				u8 payload[0x4000];	// only in FirstData
			} ring;
		};

		size_t size(size_t dataSize = 0) const
		{
			size_t sz = sizeof(type);
			switch (type) {
			case SyncReq:
				sz += sizeof(request);
				break;
			case SyncReply:
				sz += sizeof(sync);
				break;
			case Start:
				sz += sizeof(start);
				break;
			case Data:
				sz += sizeof(data.packetNumber) + dataSize;
				break;
			case Ready:
			case FirstData:
				sz += sizeof(ring.cabinets) + dataSize;
				break;
			case NAck:
				sz += sizeof(nack);
				break;
			default:
				break;
			}
			return sz;
		}
	};
	#pragma pack(pop)

	struct DataPacket
	{
		u16 number;
		std::vector<u8> data;
	};

	void sendData(const DataPacket& p)
	{
		Packet packet(Data);
		memcpy(packet.data.payload, p.data.data(), p.data.size());
		packet.data.packetNumber = p.number;
		send(&nextPeer, &packet, packet.size(p.data.size()));
	}

	void receiveData(u16 number, const u8 *data, size_t size);

	bool init();

	void createSocket();

	bool startNetwork();

	void poll()
	{
		Packet packet;
		sockaddr_in addr;
		while (true)
		{
			socklen_t len = sizeof(addr);
			int rc = recvfrom(sock, (char *)&packet, sizeof(packet), 0, (sockaddr *)&addr, &len);
			if (rc == -1)
			{
				int error = get_last_error();
				if (error == L_EWOULDBLOCK || error == L_EAGAIN)
					break;
#ifdef _WIN32
				if (error == WSAECONNRESET)
					// Happens if the previous send resulted in an ICMP Port Unreachable message
					break;
#endif
				throw Exception("Receive error: errno " + std::to_string(error));
			}
			if (rc < (int)packet.size(0))
				throw Exception("Receive error: truncated packet");
			receive(&addr, &packet, rc);
		}
	}

	bool receive(const sockaddr_in *addr, const Packet *packet, u32 size);

	void sendAck(const sockaddr_in *addr)
	{
		Packet packet(Ack);
		send(addr, &packet, packet.size());
	}

	void sendNack(const sockaddr_in *addr, NackReason reason)
	{
		Packet packet(NAck);
		packet.nack.reason = reason;
		send(addr, &packet, packet.size());
	}

	void send(const sockaddr_in *addr, const Packet *packet, u32 size)
	{
		int rc = sendto(sock, (const char *)packet, size, 0,
				(sockaddr *)addr, sizeof(*addr));
		if (rc != (int)size)
			throw Exception("Send failed: errno " + std::to_string(get_last_error()));
		DEBUG_LOG(NETWORK, "Sent port %d pckt %d size %x", ntohs(addr->sin_port), packet->type, size - (u32)packet->size(0));
	}

	sock_t sock = INVALID_SOCKET;
	int slotCount = 0;
	int slotId = 0;
	std::atomic<bool> networkStopping{ false };
	MiniUPnP miniupnp;

	sockaddr_in nextPeer;
	std::deque<DataPacket> received;
	std::deque<DataPacket> sent;		// the last ones, to send them again
	u16 nextNumber = 0;					// the packet that receive() returns next
	bool acceptAnyNumber = false;		// go on with whatever packet arrives next
	int readyBefore = 0;
	std::vector<u8> firstData;
	int firstDataCabinets = 0;
	bool _startNow = false;
	bool refusedVersion = false;	// a cabinet with another version tried to connect
	int maxSlots = 0;
	bool satelliteSupported = false;

	// Server stuff
	struct Slave
	{
		int state;
		sockaddr_in addr;
		u16 newestFpu;
	};
	std::vector<Slave> slaves;

	Slave *findSlave(const sockaddr_in *addr)
	{
		for (auto& s : slaves)
			if (s.addr.sin_port == addr->sin_port && s.addr.sin_addr.s_addr == addr->sin_addr.s_addr)
				return &s;
		return nullptr;
	}

	// Client stuff
	u32 serverIp;

public:
	static constexpr u16 SERVER_PORT = 37391;
};
extern NaomiNetwork naomiNetwork;

void setNaomiNetworkConfig(int node, int nodeCount, bool satellite = false);
std::pair<int, bool> naomiNetworkMaxNodes();
