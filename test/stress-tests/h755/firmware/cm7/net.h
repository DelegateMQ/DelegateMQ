/// @file net.h
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: lwIP over the board's Ethernet,
/// its address from DHCP.

#ifndef PUMPTRON_H755_NET_H
#define PUMPTRON_H755_NET_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start lwIP and the Ethernet interface, then wait up to timeoutMs for a
/// DHCP address. From a task (the scheduler must run).
/// @return 1 with an address, 0 if none came within the timeout (DHCP keeps
/// trying in the background).
int NetStart(uint32_t timeoutMs);

/// This board's address as text ("0.0.0.0" without one), copied into buf. A
/// copy, taken under lwIP's core lock: DHCP can change the address at any
/// time (a renewal, the cable unplugged and back), in lwIP's own thread.
void NetGetAddress(char* buf, size_t size);

#ifdef __cplusplus
}
#endif

#endif // PUMPTRON_H755_NET_H
