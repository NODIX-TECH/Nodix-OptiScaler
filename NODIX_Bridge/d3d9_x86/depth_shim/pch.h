#pragma once

// NODIX r137: what OptiScaler's pch.h gives with_dx12/dx9_depth.cpp, for the 32-bit bridge (d3d9_x86), which builds
// that same file: its LOG_* lines go to NODIX_dx9_x86.log.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS // (the PGM dump's fopen, as in OptiScaler)
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d9.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>
#include <string>

void NodixDepthLog(const std::string& text); // (d3d9_x86.cpp)

#define LOG_INFO(...) NodixDepthLog(std::format(__VA_ARGS__))
#define LOG_WARN(...) NodixDepthLog("WARN: " + std::format(__VA_ARGS__))
#define LOG_ERROR(...) NodixDepthLog("ERROR: " + std::format(__VA_ARGS__))
#define LOG_DEBUG(...) ((void) 0)
