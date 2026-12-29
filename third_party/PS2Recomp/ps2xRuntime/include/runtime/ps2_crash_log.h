#pragma once

// Writes the reason, address and call stack of a crash to stderr (Windows only; elsewhere a debugger does it).
void ps2InstallCrashLog();
