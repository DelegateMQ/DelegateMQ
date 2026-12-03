#ifndef TCP_MCU_PROTOCOL_H
#define TCP_MCU_PROTOCOL_H

/// @file TcpMcuProtocol.h
/// @brief What the board firmware and the PC host agree on: ports, frame ids,
/// DataBus topics and the service id. Included by both sides.

#include <cstdint>

namespace tcp_mcu {

// TCP ports on the board
constexpr uint16_t RAW_PORT  = 9300;  ///< Raw ArmLwipTcpTransport SERVER (echo + commands)
constexpr uint16_t LINK_PORT = 9301;  ///< LinkNode<ArmLwipTcpTransport> SERVER

// TCP port on the PC for the board's CLIENT-mode test (the board connects out)
constexpr uint16_t PC_PORT   = 9302;

// Raw-link frame ids (DmqHeader id). The board answers every frame it gets
// with an ACK first (the transport does that), then with the reply below.
constexpr uint16_t ID_ECHO          = 0x0100; ///< PC -> board: payload echoed back as ID_ECHO_REPLY
constexpr uint16_t ID_ECHO_REPLY    = 0x0101; ///< board -> PC (broadcast to every client in SERVER mode)
constexpr uint16_t ID_STATUS        = 0x0102; ///< PC -> board: ask for the client count
constexpr uint16_t ID_STATUS_REPLY  = 0x0103; ///< board -> PC: payload = 1 byte, connected client count
constexpr uint16_t ID_CONNECT_BACK  = 0x0104; ///< PC -> board: payload = "a.b.c.d" (PC address); board connects to PC_PORT
constexpr uint16_t ID_HELLO         = 0x0105; ///< board CLIENT -> PC: first frame after connecting back
constexpr uint16_t ID_BYE           = 0x0106; ///< PC -> board CLIENT: close the connect-back link

// LinkNode (DataBus) link
constexpr uint16_t RID_PC_VALUE  = 200;      ///< DelegateRemoteId of PC_VALUE
constexpr uint16_t RID_MCU_VALUE = 201;      ///< DelegateRemoteId of MCU_VALUE
constexpr const char* PC_VALUE   = "pc/value";   ///< PC -> board, int, RELIABLE
constexpr const char* MCU_VALUE  = "mcu/value";  ///< board -> PC, the value + 1000, RELIABLE
constexpr uint16_t SERVICE_ID    = 501;      ///< Request/reply: x -> x * 5 + 2

} // namespace tcp_mcu

#endif // TCP_MCU_PROTOCOL_H
