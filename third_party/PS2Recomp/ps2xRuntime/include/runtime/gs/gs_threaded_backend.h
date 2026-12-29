#pragma once

#include "runtime/gs/gs_backend.h"

#include <memory>

struct GSRegisters;

// The software rasterizer behind a thread that also decodes the GIF stream: the game thread only copies packets.
std::unique_ptr<GSRasterBackend> CreateThreadedCpuGSBackend(GSRegisters &registers);
// The same thread with OpenGL drawing; null when the window has none that will do. For the window's thread.
std::unique_ptr<GSRasterBackend> CreateOpenGLGSBackend(GSRegisters &registers);
