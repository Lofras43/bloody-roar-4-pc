#include "updates.h"

#include "NetSession.h"

#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOGDI
#define NOUSER
#include <windows.h>
#include <winhttp.h>
#endif

#ifndef PS2X_REPOSITORY
#define PS2X_REPOSITORY ""
#endif

namespace
{
    std::mutex g_mutex;
    std::string g_newer;

    // "1.10" comes after "1.9".
    std::vector<int> numbers(const std::string &version)
    {
        std::vector<int> out;
        for (size_t i = 0; i < version.size();)
        {
            if (version[i] < '0' || version[i] > '9')
            {
                ++i;
                continue;
            }
            int v = 0;
            for (; i < version.size() && version[i] >= '0' && version[i] <= '9'; ++i)
                v = v < 100000 ? v * 10 + (version[i] - '0') : v;
            out.push_back(v);
        }
        while (!out.empty() && out.back() == 0)
            out.pop_back();
        return out;
    }

    std::string fetch(const std::string &path)
    {
        std::string out;
#if defined(_WIN32)
        const HINTERNET session = WinHttpOpen(L"BloodyRoar4", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session)
            return out;
        WinHttpSetTimeouts(session, 4000, 4000, 4000, 4000);
        if (const HINTERNET server = WinHttpConnect(session, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0))
        {
            const std::wstring wide(path.begin(), path.end());
            if (const HINTERNET request = WinHttpOpenRequest(server, L"GET", wide.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE))
            {
                if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(request, nullptr))
                {
                    char piece[4096];
                    DWORD got = 0;
                    while (out.size() < (1u << 20u) && WinHttpReadData(request, piece, sizeof(piece), &got) && got > 0u)
                        out.append(piece, got);
                }
                WinHttpCloseHandle(request);
            }
            WinHttpCloseHandle(server);
        }
        WinHttpCloseHandle(session);
#else
        (void)path;
#endif
        return out;
    }

    std::string tagOf(const std::string &answer)
    {
        size_t at = answer.find("\"tag_name\"");
        if (at == std::string::npos || (at = answer.find(':', at)) == std::string::npos || (at = answer.find('"', at)) == std::string::npos)
            return {};
        const size_t end = answer.find('"', at + 1u);
        std::string tag = end == std::string::npos ? "" : answer.substr(at + 1u, std::min<size_t>(end - at - 1u, 20u));
        if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V'))
            tag.erase(0, 1);
        for (const char c : tag)
            if (!((c >= '0' && c <= '9') || c == '.'))
                return {};
        return tag;
    }
}

void Updates::look()
{
    // PS2X_UPDATE_TEST=<what the server would say>
    const char *const test = std::getenv("PS2X_UPDATE_TEST");
    const std::string repository = PS2X_REPOSITORY;
    if (repository.empty() && !test)
        return;
    std::thread([repository, answer = std::string(test ? test : "")]()
                {
        const std::string tag = tagOf(answer.empty() ? fetch("/repos/" + repository + "/releases/latest") : answer);
        if (tag.empty() || !(numbers(NetSession::version()) < numbers(tag)))
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_newer = tag; })
        .detach();
}

std::string Updates::newer()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_newer;
}

std::string Updates::page()
{
    return "https://github.com/" + std::string(PS2X_REPOSITORY) + "/releases/latest";
}
