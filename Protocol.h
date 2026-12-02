#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <algorithm>

const int HEADER_SIZE = 4;

#pragma pack(push, 1)
struct PacketHeader { unsigned short size; unsigned short id; };
struct Packet
{
	PacketHeader header;
	char message[256];
};
#pragma pack(pop)

inline Packet MakePacket(unsigned short id, const std::string& msg)
{
    Packet pkt{};
    int copyLen = std::min<int>(msg.size(), sizeof(pkt.message));
    std::memcpy(pkt.message, msg.data(), copyLen);
    pkt.header.id = id;
    pkt.header.size = static_cast<unsigned short>(HEADER_SIZE + copyLen);
    return pkt;
}

enum class MsgType : uint8_t
{
    Client,
    TradeRequest,
    TradeReject,
    TradeCancel,
    TradeConnect,
    TradeDisconnect,
    TradeOp,            // guest -> home : guest's /t command text in pkt (item/gold/ok)
    TradeDone,          // home -> guest : trade finished, result text in pkt
};

struct ShardMsg
{
    MsgType  type = MsgType::Client;
    uint64_t sessionId = 0;
    uint64_t fromSid = 0;       // 보낸 세션. Client일 땐 안 씀
    Packet   pkt{};             // Client일 때만 사용
};