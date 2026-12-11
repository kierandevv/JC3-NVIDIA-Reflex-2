#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <cstdint>
#include <cstdio>
#include <atomic>

void logf(const char* fmt, ...);
double nowMs();  // QPC milliseconds

template <class T> inline void* vfn(T* obj, int index) { return (*reinterpret_cast<void***>(obj))[index]; }
