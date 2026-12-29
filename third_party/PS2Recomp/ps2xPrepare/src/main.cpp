// Makes the game's part of the program on the machine where it will be played, from the player's own copy:
//   preparar <executable of the game> <kit folder> <module to write> [most compilers at once]
// The kit (tools/module_kit.py) has a C++ compiler and what it takes to compile the translated game without anything
// else installed. Tells how it goes in lines of the standard output: "P n" (n of 1000 done), "E reason", "OK seconds".
#include "ps2recomp/ps2_recompiler.h"
#include "vu1_compiler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <cstdlib>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace
{
    std::mutex g_out;
    void say(const std::string &line)
    {
        std::lock_guard<std::mutex> lock(g_out);
        std::fputs((line + "\n").c_str(), stdout);
        std::fflush(stdout);
    }

    std::string slurp(const fs::path &path)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            throw std::runtime_error("cannot read " + path.filename().string());
        std::ostringstream all;
        all << in.rdbuf();
        return std::move(all).str();
    }
    void spit(const fs::path &path, const std::string &text)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << text;
        out.close();
        if (!out)
            throw std::runtime_error("disk full or not writable: " + path.filename().string());
    }

    // Everything runs inside the work folder and names files relative to it, so that no path depends on the alphabet of
    // the folders above. `log` gets what the program says.
    bool run(const fs::path &program, const std::string &arguments, const std::string &log)
    {
#if defined(_WIN32)
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        const HANDLE file = CreateFileW(fs::path(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW start{};
        start.cb = sizeof(start);
        start.dwFlags = STARTF_USESTDHANDLES;
        start.hStdOutput = start.hStdError = file;
        std::wstring line = L"\"" + program.wstring() + L"\" " + std::wstring(arguments.begin(), arguments.end());
        PROCESS_INFORMATION process{};
        const BOOL ok = CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &start, &process);
        const DWORD error = GetLastError();
        if (file != INVALID_HANDLE_VALUE)
            CloseHandle(file);
        if (!ok)
            throw std::runtime_error("the compiler could not be started (" + std::to_string(error) + ")");
        WaitForSingleObject(process.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return code == 0;
#else
        return std::system(("\"" + program.string() + "\" " + arguments + " >" + log + " 2>&1").c_str()) == 0;
#endif
    }

    struct Machine
    {
        unsigned cores = 1;
        uint64_t memory = 0; // free
    };
    Machine machine()
    {
        Machine m;
        m.cores = std::max(1u, std::thread::hardware_concurrency());
#if defined(_WIN32)
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (GlobalMemoryStatusEx(&status))
            m.memory = std::min(status.ullAvailPhys, status.ullAvailPageFile);
#else
        m.memory = static_cast<uint64_t>(sysconf(_SC_AVPHYS_PAGES)) * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
#endif
        return m;
    }

    // The recompiler ends lines the way of the system.
    std::string withoutIncludes(std::string text)
    {
        std::erase(text, '\r');
        std::string out;
        out.reserve(text.size());
        for (size_t at = 0; at < text.size();)
        {
            size_t end = text.find('\n', at);
            end = end == std::string::npos ? text.size() : end + 1u;
            if (text.compare(at, 8, "#include") != 0)
                out.append(text, at, end - at);
            at = end;
        }
        return out;
    }

    struct Source
    {
        std::string name;
        bool vu1;
        uint64_t cost;
    };

    // The largest compiler was seen to take 240 MB.
    constexpr uint64_t kCompilerMemory = 300u << 20u;
    constexpr const char *kTarget = "--target=x86_64-w64-mingw32 -std=gnu++20 -march=x86-64-v3 -nostdinc -Wno-everything ";
    constexpr const char *kGame = "-O3 -fprofile-use=kit.profdata ";
    // The same arithmetic rules as vu1_fast.cpp.
    constexpr const char *kVu1 = "-O2 -fno-fast-math -ffp-contract=off -frounding-math ";

    void prepare(const fs::path &elf, const fs::path &kit, const fs::path &module, unsigned most)
    {
        const auto began = std::chrono::steady_clock::now();
        fs::path work = module;
        work += ".trabajo";
        std::error_code ignored;
        fs::remove_all(work, ignored);
        fs::create_directories(work);
        fs::current_path(work);
        const fs::path compiler = kit /
#if defined(_WIN32)
                                  "zig.exe";
#else
                                  "zig";
#endif
        for (const char *name : {"base.h", "module.cpp", "imports.s", "kit.profdata"})
            spit(name, slurp(kit / name));

        say("P 0");
        // 1. The console's main processor.
        fs::copy_file(elf, "game.elf", fs::copy_options::overwrite_existing);
        std::string config = slurp(kit / "game.toml");
        const auto set = [&config](const std::string &key, const std::string &value)
        {
            const size_t at = config.find("\n" + key + " =");
            if (at == std::string::npos)
                throw std::runtime_error("game.toml lacks " + key);
            const size_t end = config.find('\n', at + 1u);
            config.replace(at + 1u, end - at - 1u, key + " = " + value);
        };
        set("input", "\"game.elf\"");
        set("output", "\".\"");
        // One thread: it takes a second, and the order of what it writes cannot depend on the machine.
        set("single_file_output", "true\noutput_worker_threads = 1");
        spit("game.toml", config);
        {
            std::ofstream log("recompiler.log");
            std::streambuf *const out = std::cout.rdbuf(log.rdbuf()), *const err = std::cerr.rdbuf(log.rdbuf());
            bool ok = false;
            try
            {
                ps2recomp::PS2Recompiler recompiler("game.toml");
                ok = recompiler.initialize() && recompiler.recompile();
                if (ok)
                    recompiler.generateOutput();
            }
            catch (...)
            {
                std::cout.rdbuf(out);
                std::cerr.rdbuf(err);
                throw;
            }
            std::cout.rdbuf(out);
            std::cerr.rdbuf(err);
            if (!ok)
                throw std::runtime_error("the game could not be translated");
        }
        say("P 15");

        std::vector<Source> sources;
        const auto add = [&sources](const std::string &name, const std::string &text, bool vu1)
        {
            spit(name + ".cpp", text);
            // Measured: a byte of VU1 code takes about twice as long.
            sources.push_back({name, vu1, text.size() * (vu1 ? 21u : 10u) + 1000u});
        };
        {
            const std::string all = withoutIncludes(slurp("ps2_recompiled_functions.cpp"));
            static constexpr std::string_view kCut = "//====\n";
            constexpr size_t kPart = 900000u;
            int n = 0;
            for (size_t at = 0; at < all.size();)
            {
                size_t end = at + kPart < all.size() ? all.find(kCut, at + kPart) : std::string::npos;
                end = end == std::string::npos ? all.size() : end + kCut.size();
                add("g" + std::to_string(n++), all.substr(at, end - at), false);
                at = end;
            }
            fs::remove("ps2_recompiled_functions.cpp", ignored);
        }
        add("registro", withoutIncludes(slurp("register_functions.cpp")), false);
        spit("juego.h", "#include \"base.h\"\n" + withoutIncludes(slurp("ps2_recompiled_functions.h")) + withoutIncludes(slurp("ps2_recompiled_stubs.h")));

        // 2. Vector unit 1.
        {
            const std::string bytes = slurp("game.elf");
            std::set<int> entries;
            std::istringstream list(slurp(kit / "vu1_entries.txt"));
            for (std::string address; list >> address;)
                entries.insert(std::stoi(address, nullptr, 16) / 8);
            const std::vector<std::string> files = Vu1Compiler::compile(std::vector<uint8_t>(bytes.begin(), bytes.end()), entries, 97);
            for (size_t i = 0; i < files.size(); ++i)
                add("v" + std::to_string(i), withoutIncludes(files[i]), true);
        }
        spit("vu1.h", "#include \"base.h\"\n");
        sources.push_back({"module", false, 1000u});

        // 3. Compiling. Headers first, once for each set of options.
        const auto compile = [&compiler](const std::string &arguments, const std::string &name)
        {
            const std::string result = arguments.substr(arguments.rfind("-o ") + 3u);
            if (run(compiler, "clang --driver-mode=g++ " + std::string(kTarget) + arguments, name + ".log") && fs::exists(result))
                return;
            std::string why = slurp(name + ".log");
            throw std::runtime_error("the compiler failed with " + name + ": " + why.substr(0, 400));
        };
        compile(std::string(kGame) + "-x c++-header juego.h -o juego.pch", "juego");
        compile(std::string(kVu1) + "-x c++-header vu1.h -o vu1.pch", "vu1");
        say("P 20");

        uint64_t total = 0, done = 0;
        for (const Source &s : sources)
            total += s.cost;
        std::stable_sort(sources.begin(), sources.end(), [](const Source &a, const Source &b) { return a.cost > b.cost; });
        const Machine m = machine();
        unsigned workers = std::min(most ? most : m.cores, static_cast<unsigned>(std::max<uint64_t>(1u, m.memory / kCompilerMemory)));
        workers = std::max(1u, workers);
        {
            std::atomic<size_t> next{0};
            std::mutex lock;
            std::string failed;
            std::vector<std::thread> threads;
            for (unsigned i = 0; i < workers; ++i)
                threads.emplace_back([&]()
                                     {
                    for (;;)
                    {
                        const size_t at = next++;
                        if (at >= sources.size())
                            return;
                        const Source &s = sources[at];
                        const std::string arguments = std::string(s.vu1 ? kVu1 : kGame) + "-include-pch " + (s.vu1 ? "vu1.pch" : "juego.pch") + " -c " + s.name + ".cpp -o " + s.name + ".o";
                        std::string why;
                        // A compiler that ran out of memory next to the others may do alone.
                        for (int attempt = 0; attempt < 2; ++attempt)
                        {
                            try
                            {
                                why.clear();
                                compile(arguments, s.name);
                                break;
                            }
                            catch (const std::exception &e)
                            {
                                why = e.what();
                            }
                        }
                        std::lock_guard<std::mutex> hold(lock);
                        if (!why.empty())
                        {
                            if (failed.empty())
                                failed = why;
                            next = sources.size();
                            return;
                        }
                        done += s.cost;
                        say("P " + std::to_string(20u + done * 970u / total));
                    } });
            for (std::thread &thread : threads)
                thread.join();
            if (!failed.empty())
                throw std::runtime_error(failed);
        }

        // 4. One file.
        compile("-c imports.s -o imports.o", "imports");
        std::string objects = "imports.o\n";
        for (const Source &s : sources)
            objects += s.name + ".o\n";
        spit("objects.txt", objects);
        if (!run(compiler, "lld-link -lldmingw -dll -machine:x64 -nodefaultlib -entry:DllMainCRTStartup -out:module.dll @objects.txt", "link.log"))
            throw std::runtime_error("the parts could not be joined: " + slurp("link.log").substr(0, 800));
        fs::rename("module.dll", module);
        fs::current_path(work.parent_path());
        fs::remove_all(work, ignored);
        say("P 1000");
        say("OK " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - began).count()) + " " + std::to_string(workers));
    }

    int start(std::vector<fs::path> arguments)
    {
        if (arguments.size() < 3)
        {
            std::fputs("preparar <game executable> <kit folder> <module> [compilers at once]\n", stderr);
            return 2;
        }
        try
        {
            prepare(fs::absolute(arguments[0]), fs::absolute(arguments[1]), fs::absolute(arguments[2]), arguments.size() > 3 ? static_cast<unsigned>(std::stoul(arguments[3].string())) : 0u);
            return 0;
        }
        catch (const std::exception &e)
        {
            std::string why = e.what();
            std::replace(why.begin(), why.end(), '\n', ' ');
            std::replace(why.begin(), why.end(), '\r', ' ');
            say("E " + why);
            return 1;
        }
    }
}

#if defined(_WIN32)
int main()
{
    // The compilers go away with this program, however it ends.
    if (const HANDLE job = CreateJobObjectW(nullptr, nullptr))
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
        AssignProcessToJobObject(job, GetCurrentProcess());
    }
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    int count = 0;
    wchar_t **const words = CommandLineToArgvW(GetCommandLineW(), &count);
    return start(std::vector<fs::path>(words + std::min(count, 1), words + count));
}
#else
int main(int argc, char **argv)
{
    return start(std::vector<fs::path>(argv + 1, argv + argc));
}
#endif
