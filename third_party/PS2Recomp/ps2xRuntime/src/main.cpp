#include "GameModule.h"
#include "NetSession.h"
#include "ps2_runtime.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <iostream>
#include <string>
#include <filesystem>
#include <exception>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_crash_log.h"
#if defined(PS2X_LAUNCHER)
#include "launcher/launcher.h"
#include "launcher/room_overlay.h"
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }
#if defined(PS2X_DEFAULT_BOOT_ELF)
        std::cout << "Using default boot file" << std::endl;
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        throw std::runtime_error("Unable to determine executable path. Pass the guest ELF as argv[1] or define PS2X_DEFAULT_BOOT_ELF.");
#endif
    }
}

int main(int argc, char *argv[])
{
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#endif
    setupTerminateLogger();
    ps2InstallCrashLog();

    try
    {
#if defined(PS2X_LAUNCHER)
        std::string chosen;
        char *chosenArgs[2] = {argv[0], nullptr};
        if (argc < 2)
        {
            chosen = RunLauncher();
            if (chosen.empty())
                std::_Exit(0);
            chosenArgs[1] = chosen.data();
            argc = 2;
            argv = chosenArgs;
        }
#endif
        std::filesystem::path pathObj = getExecutablePath(argc, argv);

        std::string filePathStr = pathObj.string();
        std::string elfName = pathObj.filename().string();
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

        // PS2X_NET_HOST=<port> and PS2X_NET_JOIN=<address> play with somebody without going through the menu.
        {
            const char *host = std::getenv("PS2X_NET_HOST"), *join = std::getenv("PS2X_NET_JOIN");
            if ((host && *host) || (join && *join))
            {
                const std::filesystem::path cards = std::filesystem::path(filePathStr).parent_path();
                const char *folder = std::getenv("PS2X_NET_DIR");
                const std::string scratch = folder ? folder : (cards / "en_linea").string();
                if (const char *name = std::getenv("PS2X_NET_NAME"))
                    NetSession::setPlayer({name, {}});
                bool ok = host && *host ? NetSession::host(static_cast<uint16_t>(std::atoi(host)), cards.string(), scratch) : NetSession::join(join, scratch);
                while (ok)
                {
                    const NetSession::Stage stage = NetSession::poll();
                    // PS2X_NET_PEOPLE=<n>: the host starts once so many are in.
                    const char *people = std::getenv("PS2X_NET_PEOPLE");
                    if (NetSession::canStart() && static_cast<int>(NetSession::members().size()) >= (people ? std::atoi(people) : 2))
                        NetSession::start();
                    if (stage == NetSession::Stage::Ready)
                        break;
                    ok = stage != NetSession::Stage::Failed;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                if (!ok)
                {
                    std::cerr << "[net] " << NetSession::error() << std::endl;
                    return 1;
                }
#if defined(_WIN32)
                _putenv_s("PS2X_MC_ROOT", (scratch + "/mc0").c_str());
#else
                setenv("PS2X_MC_ROOT", (scratch + "/mc0").c_str(), 1);
#endif
            }
        }

#if defined(PS2X_LAUNCHER)
        if (NetSession::online())
            InstallRoomOverlay();
#endif
        if (!GameModule::load(pathObj.parent_path()))
        {
#if defined(PS2X_LAUNCHER)
            if (argv == chosenArgs)
            {
                // Without it the menu offers to make it again.
                std::error_code ignored;
                std::filesystem::rename(GameModule::file(pathObj.parent_path()), GameModule::file(pathObj.parent_path()).replace_extension(".mal"), ignored);
                ShowTrouble("No se pudo abrir el programa del juego. En el menú, ve a Instalar y prepáralo de nuevo.");
            }
#endif
            return 1;
        }
        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // This hook is to prevent leak rlimgui deps to recompiler etc
        PS2DebugPanel debugPanel;
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                static_cast<PS2DebugPanel *>(userData)->draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->shutdown();
            },
            &debugPanel);
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        // PS2X_WATCHDOG=seconds prints where every guest thread is, to diagnose hangs.
        if (const char *period = std::getenv("PS2X_WATCHDOG"))
        {
            const int seconds = std::max(1, std::atoi(period));
            std::thread([&runtime, seconds]()
                        {
                for (;;)
                {
                    std::this_thread::sleep_for(std::chrono::seconds(seconds));
                    const EeKernelSnapshot snapshot = runtime.eeScheduler().snapshot();
                    // PS2X_PEEK=address,address,...: guest words to print with every report.
                    if (const char *peek = std::getenv("PS2X_PEEK"))
                    {
                        std::fprintf(stderr, "[watchdog] peek:");
                        for (const char *cursor = peek; *cursor;)
                        {
                            char *end = nullptr;
                            const uint32_t address = static_cast<uint32_t>(std::strtoul(cursor, &end, 16));
                            if (end == cursor)
                                break;
                            uint32_t value = 0u;
                            if ((address >> 28) == 1u)
                                value = runtime.memory().readIORegister(address);
                            else
                                std::memcpy(&value, runtime.memory().getRDRAM() + (address & 0x01FFFFFCu), 4);
                            std::fprintf(stderr, " %x=%08x", address, value);
                            cursor = *end == ',' ? end + 1 : end;
                        }
                        std::fprintf(stderr, "\n");
                    }
                    for (const EeThreadSnapshot &t : snapshot.threads)
                    {
                        std::fprintf(stderr, "[watchdog] cycle=%llu running=%d tid=%d pc=%08x ra=%08x sp=%08x prio=%d status=%d wait=%d/%d depth=%u\n",
                                     static_cast<unsigned long long>(snapshot.eeCycle), snapshot.runningThreadId, t.id, t.pc, t.ra, t.sp,
                                     t.currentPriority, static_cast<int>(t.status), static_cast<int>(t.waitReason), t.waitId, t.invocationDepth);
                        // Words on the stack that follow a jal/jalr are likely return addresses.
                        uint8_t *ram = runtime.memory().getRDRAM();
                        const uint32_t sp = t.sp & 0x01FFFFF0u;
                        auto readWord = [ram](uint32_t address)
                        {
                            uint32_t value = 0u;
                            std::memcpy(&value, ram + (address & 0x01FFFFFCu), 4);
                            return value;
                        };
                        std::string calls;
                        for (uint32_t offset = 0u, found = 0u; offset < 0x1000u && sp + offset + 4u <= 0x02000000u && found < 14u; offset += 8u)
                        {
                            const uint32_t value = readWord(sp + offset);
                            if (value < 0x00100000u || value >= 0x00400000u || (value & 3u) != 0u)
                                continue;
                            const uint32_t code = readWord(value - 8u);
                            if ((code >> 26) != 3u && (code & 0xFC00003Fu) != 9u)
                                continue;
                            char text[16];
                            std::snprintf(text, sizeof(text), " %06x", value);
                            calls += text;
                            ++found;
                        }
                        std::fprintf(stderr, "[watchdog]   calls:%s\n", calls.c_str());
                    }
                } }).detach();
        }

        runtime.run();
        std::error_code ignored;
        std::filesystem::remove("logs/arrancando", ignored); // a clean exit

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
