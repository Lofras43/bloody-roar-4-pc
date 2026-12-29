#include "Replay.h"

#include "MatchWatch.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace fs = std::filesystem;
using Pad = NetSession::Pad;

namespace
{
    constexpr char kMagic[4] = {'B', 'R', '4', 'R'};
    constexpr uint8_t kFormat = 1;
    constexpr uint64_t kLead = 90; // blanks drawn before the fight, for everything to be in place again
    constexpr Pad kNeutral{0xFF, 0xFF, 0x80, 0x80, 0x80, 0x80};
    enum Tag : uint8_t
    {
        kRun = 1, // u16 blanks, both pads
        kFight,   // u32 blank, the people of both sides
        kEnd,     // u32 blank, the winner
    };

    struct Out
    {
        std::vector<uint8_t> bytes;
        template <typename T>
        void put(T v)
        {
            const auto *p = reinterpret_cast<const uint8_t *>(&v);
            bytes.insert(bytes.end(), p, p + sizeof(v));
        }
        void block(const void *data, size_t size)
        {
            put(static_cast<uint32_t>(size));
            const auto *p = static_cast<const uint8_t *>(data);
            bytes.insert(bytes.end(), p, p + size);
        }
    };
    struct In
    {
        const uint8_t *at, *end;
        bool ok = true;
        template <typename T>
        T get()
        {
            T v{};
            if (static_cast<size_t>(end - at) < sizeof(v))
                ok = false;
            else
                std::memcpy(&v, at, sizeof(v)), at += sizeof(v);
            return v;
        }
        std::vector<uint8_t> block(size_t most)
        {
            const uint32_t size = get<uint32_t>();
            if (!ok || size > most || size > static_cast<size_t>(end - at))
            {
                ok = false;
                return {};
            }
            std::vector<uint8_t> out(at, at + size);
            at += size;
            return out;
        }
        std::string text()
        {
            const std::vector<uint8_t> b = block(256);
            return {b.begin(), b.end()};
        }
    };

    struct Run
    {
        uint64_t from;
        std::array<Pad, 2> pads;
    };

    fs::path g_folder;
    int g_most = 0;

    // Being made.
    std::ofstream g_file;
    Out g_out;
    std::array<Pad, 2> g_last{kNeutral, kNeutral};
    uint16_t g_count = 0;
    bool g_fighting = false, g_open = false;
    MatchWatch g_watch(true);

    // Being watched.
    std::vector<Run> g_runs;
    size_t g_run = 0;
    Replay::Session g_session;
    Replay::Start g_start;
    std::atomic<bool> g_playing{false}, g_skipping{false}, g_wantsNext{false}, g_over{false};
    std::atomic<int> g_fight{0};
    std::atomic<uint64_t> g_tick{0}, g_target{0}, g_skipFrom{0};

    bool read(const fs::path &file, Replay::Session &session, Replay::Start *start, std::vector<Run> *runs)
    {
        std::ifstream stream(file, std::ios::binary);
        const std::vector<char> data((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        const auto *p = reinterpret_cast<const uint8_t *>(data.data());
        In in{p, p + data.size()};
        if (data.size() < 8u || std::memcmp(p, kMagic, 4) != 0)
            return false;
        in.at += 4;
        if (in.get<uint8_t>() != kFormat)
            return false;
        session.file = file;
        session.version = in.text();
        session.usable = session.version == NetSession::version();
        Replay::Start s;
        session.when = s.epoch = in.get<int64_t>();
        const uint8_t flags = in.get<uint8_t>();
        s.all = flags & 1u, s.wide = flags & 2u, session.room = s.room = flags & 4u;
        const uint8_t people = in.get<uint8_t>();
        for (int i = 0; i < people && in.ok; ++i)
            s.names.push_back(in.text());
        session.names = s.names;
        s.cards = in.block(64u << 20u);
        if (!in.ok)
            return false;
        uint64_t tick = 1;
        while (in.at < in.end)
        {
            // One that was cut short is good up to there.
            const uint8_t tag = in.get<uint8_t>();
            if (tag == kRun)
            {
                const uint16_t count = in.get<uint16_t>();
                Run run{tick, {}};
                for (Pad &pad : run.pads)
                    for (uint8_t &b : pad)
                        b = in.get<uint8_t>();
                if (!in.ok)
                    break;
                if (runs)
                    runs->push_back(run);
                tick += count;
            }
            else if (tag == kFight)
            {
                Replay::Fight fight;
                fight.from = in.get<uint32_t>();
                for (int &who : fight.people)
                    who = in.get<int8_t>();
                if (!in.ok)
                    break;
                session.fights.push_back(fight);
            }
            else if (tag == kEnd)
            {
                const uint32_t at = in.get<uint32_t>();
                const int winner = in.get<int8_t>();
                if (!in.ok)
                    break;
                if (!session.fights.empty())
                    session.fights.back().to = at, session.fights.back().winner = winner;
            }
            else
                break;
        }
        session.blanks = tick - 1u;
        if (start)
            *start = std::move(s);
        return true;
    }

    void flushRun()
    {
        if (g_count == 0u)
            return;
        g_out.put(static_cast<uint8_t>(kRun));
        g_out.put(g_count);
        for (const Pad &pad : g_last)
            for (const uint8_t b : pad)
                g_out.put(b);
        g_count = 0;
    }
    void write()
    {
        g_file.write(reinterpret_cast<const char *>(g_out.bytes.data()), static_cast<std::streamsize>(g_out.bytes.size()));
        g_file.flush();
        g_out.bytes.clear();
    }

    void aim(uint64_t from, int fight)
    {
        g_fight = fight;
        const uint64_t at = fight >= 0 && fight < static_cast<int>(g_session.fights.size()) ? g_session.fights[static_cast<size_t>(fight)].from : 0u;
        g_skipFrom = from;
        g_target = at > kLead ? at - kLead : 0u;
        g_skipping = g_target.load() > from + 2u;
    }
}

std::vector<Replay::Session> Replay::list(const fs::path &folder)
{
    std::vector<Session> out;
    std::error_code e;
    for (fs::directory_iterator it(folder, e), end; !e && it != end; it.increment(e))
        if (it->path().extension() == ".br4r")
            if (Session s; read(it->path(), s, nullptr, nullptr) && s.blanks > 600u)
                out.push_back(std::move(s));
    std::sort(out.begin(), out.end(), [](const Session &a, const Session &b) { return a.when > b.when; });
    return out;
}

void Replay::keep(const fs::path &folder, int most)
{
    g_folder = folder;
    g_most = most;
}

bool Replay::open(const fs::path &file, int fight, const fs::path &)
{
    g_session = {};
    g_runs.clear();
    g_run = 0;
    if (!read(file, g_session, &g_start, &g_runs) || !g_session.usable || g_runs.empty())
        return false;
    g_playing = true;
    g_over = false;
    aim(0u, fight);
    return true;
}

bool Replay::recording() { return !g_playing && !g_folder.empty(); }

void Replay::begin(const Start &start)
{
    if (!recording())
        return;
    std::error_code e;
    fs::create_directories(g_folder, e);
    std::vector<fs::path> old;
    for (fs::directory_iterator it(g_folder, e), end; !e && it != end; it.increment(e))
        if (it->path().extension() == ".br4r")
            old.push_back(it->path());
    // Their names are the times they were made at.
    std::sort(old.begin(), old.end());
    for (size_t i = 0; old.size() - i >= static_cast<size_t>(std::max(g_most, 1)) && i < old.size(); ++i)
        fs::remove(old[i], e);
    char name[64];
    const std::time_t when = static_cast<std::time_t>(start.epoch);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &when);
#else
    localtime_r(&when, &local);
#endif
    std::strftime(name, sizeof(name), "%Y-%m-%d %H-%M-%S.br4r", &local);
    g_file.open(g_folder / name, std::ios::binary | std::ios::trunc);
    if (!g_file)
    {
        std::fprintf(stderr, "[replay] cannot write to %s\n", g_folder.string().c_str());
        g_folder.clear();
        return;
    }
    g_out.bytes.assign(kMagic, kMagic + 4);
    g_out.put(kFormat);
    const std::string version = NetSession::version();
    g_out.block(version.data(), version.size());
    g_out.put(start.epoch);
    g_out.put(static_cast<uint8_t>((start.all ? 1 : 0) | (start.wide ? 2 : 0) | (start.room ? 4 : 0)));
    g_out.put(static_cast<uint8_t>(start.names.size()));
    for (const std::string &who : start.names)
        g_out.block(who.data(), std::min<size_t>(who.size(), 256u));
    g_out.block(start.cards.data(), start.cards.size());
    write();
    g_open = true;
}

void Replay::blank(uint64_t tick, const std::array<Pad, 2> &pads, const uint8_t *ram, size_t ramSize, const std::array<int, 2> &seats)
{
    if (g_playing)
    {
        g_tick = tick;
        if (g_wantsNext.exchange(false))
            if (const int next = g_fight + (g_skipping ? 1 : 1); next < static_cast<int>(g_session.fights.size()))
                aim(tick, next);
        if (g_skipping && tick >= g_target)
        {
            g_skipping = false;
            std::fprintf(stderr, "[replay] drawing from blank %llu\n", static_cast<unsigned long long>(tick));
        }
        while (!g_skipping && g_fight + 1 < static_cast<int>(g_session.fights.size()) && tick >= g_session.fights[static_cast<size_t>(g_fight + 1)].from)
            ++g_fight;
        g_over = tick > g_session.blanks;
        return;
    }
    if (!g_open)
        return;
    if (pads != g_last || g_count == 0xFFFFu)
    {
        flushRun();
        g_last = pads;
    }
    ++g_count;
    const MatchWatch::Result result = g_watch.look(ram, ramSize);
    const bool fighting = g_watch.fighting() && g_watch.fresh();
    if (fighting && !g_fighting)
    {
        flushRun();
        g_out.put(static_cast<uint8_t>(kFight));
        g_out.put(static_cast<uint32_t>(tick));
        for (int side = 0; side < 2; ++side)
            g_out.put(static_cast<int8_t>(g_watch.machine(side) ? -1 : seats[static_cast<size_t>(side)]));
        g_fighting = true;
    }
    if (result != MatchWatch::kNone)
    {
        flushRun();
        g_out.put(static_cast<uint8_t>(kEnd));
        g_out.put(static_cast<uint32_t>(tick));
        g_out.put(static_cast<int8_t>(result));
        g_fighting = false;
        write();
    }
    else if (!g_watch.fighting())
        g_fighting = false;
    if (tick % 600u == 0u)
    {
        flushRun();
        write();
    }
}

void Replay::end()
{
    if (!g_open)
        return;
    flushRun();
    write();
    g_file.close();
    g_open = false;
}

bool Replay::playing() { return g_playing; }
const Replay::Start &Replay::played() { return g_start; }
bool Replay::skipping() { return g_skipping.load(std::memory_order_relaxed); }
void Replay::next() { g_wantsNext = true; }

std::array<Pad, 2> Replay::pads(uint64_t tick)
{
    if (tick > g_session.blanks)
        return {kNeutral, kNeutral};
    while (g_run + 1u < g_runs.size() && g_runs[g_run + 1u].from <= tick)
        ++g_run;
    return g_runs[g_run].pads;
}

Replay::Status Replay::status()
{
    Status out;
    out.playing = g_playing;
    if (!out.playing)
        return out;
    out.skipping = g_skipping;
    out.over = g_over;
    out.fight = g_fight;
    out.fights = static_cast<int>(g_session.fights.size());
    const uint64_t from = g_skipFrom, to = g_target;
    out.progress = to > from ? std::clamp(static_cast<float>(g_tick - from) / static_cast<float>(to - from), 0.0f, 1.0f) : 1.0f;
    return out;
}
