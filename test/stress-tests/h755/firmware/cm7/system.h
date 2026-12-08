/// @file system.h
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: system setup (system.c).

#ifndef PUMPTRON_H755_SYSTEM_H
#define PUMPTRON_H755_SYSTEM_H

#ifdef __cplusplus
extern "C" {
#endif

/// MPU, caches, clocks (400 MHz), the console and LEDs. First thing in main().
void SystemSetup(void);

/// Release the Cortex-M4 from its boot wait (HSEM 0)
void SystemReleaseCm4(void);

#ifdef __cplusplus
}
#endif

#endif // PUMPTRON_H755_SYSTEM_H
