#include "runtime/ps2_crash_log.h"

#if defined(_WIN32)
#include <windows.h>

#include <cstdint>
#include <cstdio>

namespace
{
    void describe(const char *label, const void *address)
    {
        HMODULE module = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<const char *>(address), &module))
            GetModuleFileNameA(module, name, sizeof(name));
        std::fprintf(stderr, "[crash] %s %p = %s+0x%llx\n", label, address, name,
                     static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module)));
    }

    LONG WINAPI onCrash(EXCEPTION_POINTERS *info)
    {
        std::fprintf(stderr, "[crash] code=0x%08lx thread=%lu\n", info->ExceptionRecord->ExceptionCode, GetCurrentThreadId());
        describe("at", info->ExceptionRecord->ExceptionAddress);
        if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2)
            std::fprintf(stderr, "[crash] %s 0x%llx\n", info->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                         static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]));
#if defined(_M_X64) || defined(__x86_64__)
        CONTEXT context = *info->ContextRecord;
        for (int depth = 0; depth < 24 && context.Rip != 0; ++depth)
        {
            describe("frame", reinterpret_cast<const void *>(context.Rip));
            std::fflush(stderr);
            DWORD64 base = 0;
            PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
            if (function)
            {
                void *handlerData = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handlerData, &frame, nullptr);
            }
            else if (depth == 0)
            {
                // A jump to nowhere: the caller's address is on top of the stack.
                context.Rip = *reinterpret_cast<const DWORD64 *>(context.Rsp);
                context.Rsp += 8;
            }
            else
                break;
        }
#endif
        std::fflush(stderr);
        TerminateProcess(GetCurrentProcess(), info->ExceptionRecord->ExceptionCode);
        return EXCEPTION_EXECUTE_HANDLER;
    }
}

void ps2InstallCrashLog()
{
    SetUnhandledExceptionFilter(onCrash);
}
#else
void ps2InstallCrashLog() {}
#endif
