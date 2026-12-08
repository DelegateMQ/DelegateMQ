#ifndef DMQ_TEST_MOCK_ZEPHYR_KERNEL_H
#define DMQ_TEST_MOCK_ZEPHYR_KERNEL_H
// Minimal stub for unit-testing ZephyrTcpTransport.h on desktop hosts.
// The Kconfig options ZephyrTcpTransport requires (autoconf.h on a real build)
#define CONFIG_NET_CONTEXT_RCVTIMEO 1
#endif
