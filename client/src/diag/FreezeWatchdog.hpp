#pragma once

#include <cstdint>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace svplus::client::diag {

/// Game freeze watchdog. The game thread marks every drawn frame; a background thread notices when
/// frames stop while the game is in front (or Windows already flags its window as not responding),
/// samples where the game thread is stuck and writes it to the log:
///   - after 5 s: a warning with the game thread's position and an approximate call stack;
///   - after 30 s: an error with a new sample (a freeze that ends with the game closed by force);
///   - when frames resume: how long the game was stopped.
/// Minimized or alt-tabbed games are never counted (GTA stops drawing when it is not in front).

/// Game thread, once per frame (render hook).
void noteGameFrame(HWND gameWindow) noexcept;

/// Background thread (the PC audio thread), as often as it likes; checks every 250 ms.
void pollFreezeWatchdog() noexcept;

/// False while the game has been stopped for 3 s or more (see above). Control packets are read on
/// the game thread, so the voice handshake cannot complete meanwhile.
[[nodiscard]] bool isGameResponding() noexcept;

} // namespace svplus::client::diag
