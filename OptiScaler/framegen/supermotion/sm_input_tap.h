#pragma once

// Super Motion's Adaptive Motion Learning hears the mouse, keys and pads through OptiScaler's own raw input hooks
// (menu\input\input_system_raw.cpp: GetRawInputData / GetRawInputBuffer), read-only, as the game reads them.
//
// In the MFG SUPER MOTION app the engine ran in a process of its own and registered raw input for itself. Inside
// the game that is wrong: Windows keeps ONE raw input target per device in a process, so the engine's
// RegisterRawInputDevices took the mouse away from the game (or the game took it back and AML heard nothing).
// Nothing is registered here; the tap only sees what the game itself asks for.

#include <windows.h>
#include <atomic>

namespace SuperMotionInputTap
{
using Sink = void (*)(const RAWINPUT& input);

inline std::atomic<Sink> sink { nullptr };

// The same HRAWINPUT can be read more than once by a game (size first, then data, or twice for its own reasons)
inline std::atomic<HRAWINPUT> lastHandle { nullptr };

inline void Feed(const RAWINPUT& input, HRAWINPUT handle = nullptr)
{
    const Sink s = sink.load(std::memory_order_acquire);
    if (s == nullptr)
        return;

    if (handle != nullptr && lastHandle.exchange(handle) == handle)
        return;

    s(input);
}
} // namespace SuperMotionInputTap
