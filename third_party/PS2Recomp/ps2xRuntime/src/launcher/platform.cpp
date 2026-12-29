#include "Words.h"
#include "launcher.h"
#include "launcher_internal.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#else
#include <cstdio>
#include <unistd.h>
#endif

namespace launcher
{
    std::filesystem::path programDirectory()
    {
#if defined(_WIN32)
        std::wstring path(32768, L'\0');
        path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
        return std::filesystem::path(path).parent_path();
#else
        std::error_code ignored;
        return std::filesystem::read_symlink("/proc/self/exe", ignored).parent_path();
#endif
    }

    void setEnvironment(const char *name, const char *value)
    {
#if defined(_WIN32)
        _putenv_s(name, value ? value : "");
#else
        if (value)
            setenv(name, value, 1);
        else
            unsetenv(name);
#endif
    }

    bool canPickFile()
    {
#if defined(_WIN32)
        return true;
#else
        return false;
#endif
    }

#if defined(_WIN32)
    static std::filesystem::path pick(void *window, const wchar_t *title, const wchar_t *kinds)
    {
        std::wstring path(32768, L'\0');
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = static_cast<HWND>(window);
        dialog.lpstrFilter = kinds;
        dialog.lpstrFile = path.data();
        dialog.nMaxFile = static_cast<DWORD>(path.size());
        dialog.lpstrTitle = title;
        // The working directory is where the game is looked for.
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (GetOpenFileNameW(&dialog))
            return std::filesystem::path(path.c_str());
        return {};
    }
    std::filesystem::path pickDiscImage(void *window)
    {
        return pick(window, L"Elige tu disco de Bloody Roar 4", L"Imagen de disco (*.iso, *.bin)\0*.iso;*.bin\0Todos los archivos\0*.*\0");
    }
    std::filesystem::path pickPicture(void *window)
    {
        return pick(window, L"Elige tu avatar", L"Imagen (*.png, *.jpg, *.bmp)\0*.png;*.jpg;*.jpeg;*.bmp\0Todos los archivos\0*.*\0");
    }
#else
    std::filesystem::path pickDiscImage(void *) { return {}; }
    std::filesystem::path pickPicture(void *) { return {}; }
#endif

#if defined(_WIN32)
    int runQuietly(const std::filesystem::path &program, const std::vector<std::filesystem::path> &arguments,
                   const std::function<void(const std::string &)> &line, const std::function<bool()> &carryOn)
    {
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE ours = nullptr, theirs = nullptr;
        if (!CreatePipe(&ours, &theirs, &inherit, 0))
            return -1;
        SetHandleInformation(ours, HANDLE_FLAG_INHERIT, 0);
        // Whatever it starts ends with it, and it ends with this program.
        const HANDLE job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

        std::wstring words = L"\"" + program.wstring() + L"\"";
        for (const std::filesystem::path &argument : arguments)
            words += L" \"" + argument.wstring() + L"\"";
        STARTUPINFOW start{};
        start.cb = sizeof(start);
        start.dwFlags = STARTF_USESTDHANDLES;
        start.hStdOutput = theirs;
        start.hStdError = theirs;
        PROCESS_INFORMATION process{};
        const BOOL ok = CreateProcessW(program.c_str(), words.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &start, &process);
        const DWORD error = GetLastError();
        CloseHandle(theirs);
        DWORD code = static_cast<DWORD>(-1);
        if (ok)
        {
            AssignProcessToJobObject(job, process.hProcess);
            ResumeThread(process.hThread);
            std::string pending;
            for (bool more = true; more;)
            {
                if (!carryOn())
                {
                    TerminateJobObject(job, static_cast<UINT>(-1));
                    break;
                }
                // Looks for its end first: what it said before is still in the pipe.
                more = WaitForSingleObject(process.hProcess, 100) == WAIT_TIMEOUT;
                DWORD waiting = 0;
                while (PeekNamedPipe(ours, nullptr, 0, nullptr, &waiting, nullptr) && waiting != 0)
                {
                    char data[4096];
                    DWORD got = 0;
                    if (!ReadFile(ours, data, std::min<DWORD>(waiting, sizeof(data)), &got, nullptr) || got == 0)
                        break;
                    pending.append(data, got);
                }
                for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1u))
                {
                    std::string text = pending.substr(0, end);
                    if (!text.empty() && text.back() == '\r')
                        text.pop_back();
                    line(text);
                }
            }
            WaitForSingleObject(process.hProcess, 5000);
            GetExitCodeProcess(process.hProcess, &code);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
        }
        else
            line("E preparar.exe: " + std::to_string(error));
        CloseHandle(ours);
        CloseHandle(job);
        return static_cast<int>(code);
    }
#else
    int runQuietly(const std::filesystem::path &program, const std::vector<std::filesystem::path> &arguments,
                   const std::function<void(const std::string &)> &line, const std::function<bool()> &carryOn)
    {
        std::string words = "\"" + program.string() + "\"";
        for (const std::filesystem::path &argument : arguments)
            words += " \"" + argument.string() + "\"";
        FILE *const pipe = popen(words.c_str(), "r");
        if (!pipe)
            return -1;
        char data[1024];
        while (carryOn() && std::fgets(data, sizeof(data), pipe))
        {
            std::string text = data;
            while (!text.empty() && text.back() == '\n')
                text.pop_back();
            line(text);
        }
        return pclose(pipe);
    }
#endif

    std::string utf8(const std::filesystem::path &path)
    {
        const std::u8string text = path.u8string();
        return {text.begin(), text.end()};
    }

    std::filesystem::path fromUtf8(const std::string &text)
    {
        return std::filesystem::path(std::u8string(text.begin(), text.end()));
    }
}

void ShowTrouble(const char *text)
{
    const std::string said = Words::tr(text);
#if defined(_WIN32)
    MessageBoxW(nullptr, launcher::fromUtf8(said).c_str(), L"Bloody Roar 4", MB_ICONWARNING);
#else
    std::cerr << said << std::endl;
#endif
}
