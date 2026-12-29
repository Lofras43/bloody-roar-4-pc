#include "NetSession.h"
#include "Replay.h"
#include "Words.h"
#include "MatchWatch.h"
#include "udp_socket.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <thread>

#ifndef BR4_VERSION
#define BR4_VERSION "1.0"
#endif

namespace
{
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;
    using NetSession::Pad;
    using NetSession::Stage;
    using NetSession::kRoom;

    constexpr uint32_t kMagic = 0x344E5242u; // "BRN4"
    constexpr uint16_t kProtocol = 5;
    constexpr Pad kNeutral{0xFF, 0xFF, 0x80, 0x80, 0x80, 0x80};
    constexpr size_t kChunk = 1024;
    constexpr size_t kRing = 4096;
    constexpr size_t kSlices = 64;
    constexpr size_t kNameSize = 48, kPortraitSize = static_cast<size_t>(NetSession::kPortrait) * NetSession::kPortrait * 3u;
    constexpr size_t kPlayerSize = kNameSize + kPortraitSize;

    enum class Kind : uint8_t
    {
        // In the room.
        Hello,   // newcomer: version
        Welcome, // host: who you are, date, size and hash of the cards
        Refused, // host: its version, or why
        Want,    // which block (0 the host's cards, otherwise the player with that id), and which chunks of it
        Chunk,
        Ping,
        Pong,
        Roster,  // host: everybody
        State,   // to the host: whether all is here, ping
        Start,   // host: the order to play in, the delay to begin with
        Started,
        // Playing.
        Input,
        Bye,
    };

    struct Writer
    {
        std::vector<uint8_t> bytes;
        explicit Writer(Kind kind)
        {
            put(kMagic);
            put(kind);
        }
        template <typename T>
        void put(const T &value)
        {
            const auto *p = reinterpret_cast<const uint8_t *>(&value);
            bytes.insert(bytes.end(), p, p + sizeof(T));
        }
        void raw(const void *data, size_t size)
        {
            const auto *p = static_cast<const uint8_t *>(data);
            bytes.insert(bytes.end(), p, p + size);
        }
        void text(const std::string &value)
        {
            put(static_cast<uint8_t>(std::min<size_t>(value.size(), 60)));
            raw(value.data(), std::min<size_t>(value.size(), 60));
        }
    };
    struct Reader
    {
        const uint8_t *at, *end;
        bool ok = true;
        template <typename T>
        T get()
        {
            T value{};
            if (static_cast<size_t>(end - at) < sizeof(T))
                ok = false;
            else
            {
                std::memcpy(&value, at, sizeof(T));
                at += sizeof(T);
            }
            return value;
        }
        std::string text()
        {
            const size_t size = get<uint8_t>();
            if (!ok || static_cast<size_t>(end - at) < size)
            {
                ok = false;
                return {};
            }
            std::string value(reinterpret_cast<const char *>(at), size);
            at += size;
            return value;
        }
    };

    uint64_t hashBytes(const uint8_t *data, size_t size)
    {
        uint64_t h[4] = {0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
        size_t i = 0;
        for (; i + 32u <= size; i += 32u)
            for (size_t k = 0; k < 4u; ++k)
            {
                uint64_t v;
                std::memcpy(&v, data + i + k * 8u, 8u);
                h[k] = (h[k] ^ v) * 0xFF51AFD7ED558CCDull;
                h[k] = (h[k] << 29u) | (h[k] >> 35u);
            }
        uint64_t out = size;
        for (; i < size; ++i)
            out = (out ^ data[i]) * 1099511628211ull;
        for (uint64_t part : h)
        {
            out = (out ^ part) * 0xC4CEB9FE1A85EC53ull;
            out ^= out >> 33u;
        }
        return out;
    }

    // ---- The memory cards as one block: count, then for each file its path, size and bytes ----

    std::vector<uint8_t> packCards(const fs::path &folder)
    {
        std::vector<uint8_t> out(4, 0);
        uint32_t count = 0;
        for (const char *card : {"mc0", "mc1"})
        {
            std::error_code e;
            std::vector<fs::path> files;
            for (fs::recursive_directory_iterator it(folder / card, e), end; !e && it != end; it.increment(e))
                if (it->is_regular_file(e) && it->file_size(e) < (8u << 20u))
                    files.push_back(it->path());
            std::sort(files.begin(), files.end());
            for (const fs::path &file : files)
            {
                const std::string name = fs::relative(file, folder, e).generic_string();
                std::ifstream in(file, std::ios::binary);
                const std::vector<char> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                const uint32_t sizes[2] = {static_cast<uint32_t>(name.size()), static_cast<uint32_t>(data.size())};
                const auto *p = reinterpret_cast<const uint8_t *>(sizes);
                out.insert(out.end(), p, p + sizeof(sizes));
                out.insert(out.end(), name.begin(), name.end());
                out.insert(out.end(), data.begin(), data.end());
                ++count;
            }
        }
        std::memcpy(out.data(), &count, 4);
        return out;
    }

    bool unpackCards(const std::vector<uint8_t> &block, const fs::path &folder)
    {
        std::error_code e;
        for (const char *card : {"mc0", "mc1"})
        {
            fs::remove_all(folder / card, e);
            fs::create_directories(folder / card, e);
        }
        Reader in{block.data(), block.data() + block.size()};
        const uint32_t count = in.get<uint32_t>();
        for (uint32_t i = 0; i < count && in.ok; ++i)
        {
            const uint32_t nameSize = in.get<uint32_t>(), dataSize = in.get<uint32_t>();
            if (!in.ok || nameSize > 512u || static_cast<size_t>(in.end - in.at) < static_cast<size_t>(nameSize) + dataSize)
                return false;
            const std::string name(reinterpret_cast<const char *>(in.at), nameSize);
            in.at += nameSize;
            // It comes from another machine: only ever a plain path inside the two cards.
            const fs::path path(name);
            bool safe = (name.rfind("mc0/", 0) == 0 || name.rfind("mc1/", 0) == 0) && path.is_relative() && name.find_first_of("\\:") == std::string::npos && name.find('\0') == std::string::npos;
            for (const fs::path &part : path)
                safe = safe && part != "..";
            if (!safe)
                return false;
            fs::create_directories((folder / path).parent_path(), e);
            std::ofstream(folder / path, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char *>(in.at), dataSize);
            in.at += dataSize;
        }
        return in.ok;
    }

    // A block that comes in pieces, in any order.
    struct Incoming
    {
        std::vector<uint8_t> bytes;
        std::vector<bool> have;
        size_t missing = 0;
        void expect(size_t size)
        {
            bytes.assign(size, 0);
            have.assign((size + kChunk - 1u) / kChunk, false);
            missing = have.size();
        }
        void take(uint32_t index, const uint8_t *data, size_t size)
        {
            if (index >= have.size() || have[index])
                return;
            const size_t at = static_cast<size_t>(index) * kChunk;
            if (size != std::min(kChunk, bytes.size() - at))
                return;
            std::memcpy(bytes.data() + at, data, size);
            have[index] = true;
            --missing;
        }
        float done() const { return have.empty() ? 1.0f : 1.0f - static_cast<float>(missing) / static_cast<float>(have.size()); }
    };

    // Name, padded with zeros, and picture.
    std::vector<uint8_t> packPlayer(const NetSession::Player &player)
    {
        std::vector<uint8_t> out(kPlayerSize, 0);
        std::memcpy(out.data(), player.name.data(), std::min(player.name.size(), kNameSize - 1u));
        if (player.portrait.size() == kPortraitSize)
            std::memcpy(out.data() + kNameSize, player.portrait.data(), kPortraitSize);
        return out;
    }
    NetSession::Player unpackPlayer(const std::vector<uint8_t> &block)
    {
        NetSession::Player out;
        if (block.size() != kPlayerSize)
            return out;
        for (size_t i = 0; i < kNameSize && block[i] != 0u; ++i)
            if (block[i] >= 32u && block[i] != 127u)
                out.name.push_back(static_cast<char>(block[i]));
        out.portrait.assign(block.begin() + kNameSize, block.end());
        return out;
    }

    // ---- State -------------------------------------------------------------------------------------

    // What somebody does at one blank. Only the host commands: n is that person n - 1 has gone.
    struct Step
    {
        Pad pad = kNeutral;
        uint8_t command = 0;
    };
    constexpr uint64_t kNever = ~uint64_t{0};

    // Everything one person does, by the blank it counts at, and what goes with it. Whoever has more of it passes it on,
    // so it arrives even where two of them cannot reach each other.
    struct Stream
    {
        std::vector<Step> steps = std::vector<Step>(kRing);
        uint64_t until = 0;       // the first blank without one
        uint64_t gone = kNever;   // from here on, nothing more comes: neutral
        int64_t stamp = 0;        // the blank they were at when they last said something
        std::array<int16_t, kRoom> view{};  // how far behind them each of the others seemed then
        std::array<uint8_t, kRoom> report{}; // how long the pads of each take to reach them, in quarters of a blank
        // Measured here.
        double offset = 0.0; // how far ahead of them this side runs, in blanks, smoothed
        std::array<int, 240> lags{};
        size_t lagCount = 0;
    };

    struct Person
    {
        int id = 0;
        NetAddress address;
        std::vector<uint8_t> block; // the player as it travels; empty until it is here
        NetSession::Player player;
        Incoming incoming;
        bool ready = false, started = false, bye = false;
        int ping = 0;
        Clock::time_point heard{}, asked{};
        std::array<uint64_t, kRoom> has{};      // of each stream
        std::map<uint64_t, uint64_t> hashes;    // theirs, until this side gets there
    };

    struct Session
    {
        UdpSocket socket;
        bool isHost = false, connected = false, playing = false;
        NetAddress hostAddress;
        std::string scratch, failure;
        Stage stage = Stage::Idle;
        int64_t epoch = 0;
        uint32_t token = 0;
        std::vector<uint8_t> mine; // this player's block
        bool wantsAll = true, all = true;    // the fighters: here, and in this game
        bool wantsWide = false, wide = false; // the picture of the fights, likewise

        // The room.
        std::vector<Person> people; // the host first
        int myId = 0, nextId = 2;
        uint8_t revision = 1; // of who is in it
        std::vector<uint8_t> cards;
        uint64_t cardsHash = 0;
        Incoming cardsIn;
        bool cardsReady = false, starting = false;
        std::vector<int> pings;
        uint32_t pingId = 0;
        std::map<uint32_t, Clock::time_point> pinged;
        Clock::time_point began{}, hello{}, heard{}, told{}, pingedAt{}, wanted{}, startSent{};

        // Playing.
        int me = 0, delay = 2;
        std::vector<Stream> streams;
        uint64_t tick = 0;
        std::array<Pad, 2> now{kNeutral, kNeutral};
        std::array<int, 2> seats{-1, -1};
        std::vector<int> line;
        std::deque<uint8_t> commands;
        MatchWatch match;
        std::array<std::pair<uint64_t, uint64_t>, 256> hashes{}; // blank, hash of its slice
        uint64_t checked = 0;
        int roomy = 0;
        Clock::duration waited{}, trail{};
        uint64_t waits = 0;
        Clock::time_point sent{};

        std::mutex statusMutex;
        NetSession::Status status;
        std::vector<NetSession::Player> players;
    } s;

    // Trouble on the line for tests: PS2X_NET_LAG (ms each way), PS2X_NET_JITTER (ms), PS2X_NET_LOSS (percent).
    struct Trouble
    {
        struct Late
        {
            Clock::time_point when;
            NetAddress to;
            std::vector<uint8_t> bytes;
        };
        int lag = 0, jitter = 0, loss = 0;
        std::mt19937 random{std::random_device{}()};
        std::deque<Late> queue;
        Trouble()
        {
            auto number = [](const char *name) { const char *v = std::getenv(name); return v ? std::atoi(v) : 0; };
            lag = number("PS2X_NET_LAG");
            jitter = number("PS2X_NET_JITTER");
            loss = number("PS2X_NET_LOSS");
        }
        bool any() const { return lag || jitter || loss; }
    };
    Trouble &trouble()
    {
        static Trouble t;
        return t;
    }

    void flushTrouble()
    {
        Trouble &t = trouble();
        const auto now = Clock::now();
        for (size_t i = 0; i < t.queue.size();)
            if (t.queue[i].when <= now)
            {
                s.socket.send(t.queue[i].to, t.queue[i].bytes.data(), t.queue[i].bytes.size());
                t.queue.erase(t.queue.begin() + static_cast<ptrdiff_t>(i));
            }
            else
                ++i;
    }

    void send(const Writer &packet, const NetAddress &to)
    {
        if (to.ip == 0u)
            return;
        Trouble &t = trouble();
        if (t.any())
        {
            if (static_cast<int>(t.random() % 100u) < t.loss)
                return;
            t.queue.push_back({Clock::now() + std::chrono::milliseconds(t.lag + (t.jitter ? static_cast<int>(t.random() % static_cast<unsigned>(t.jitter)) : 0)), to, packet.bytes});
            return;
        }
        s.socket.send(to, packet.bytes.data(), packet.bytes.size());
    }

    bool receive(NetAddress &from, std::vector<uint8_t> &buffer, Reader &in, Kind &kind, int waitMs)
    {
        if (trouble().any())
        {
            flushTrouble();
            waitMs = std::min(waitMs, 1);
        }
        buffer.resize(2048);
        const size_t size = s.socket.receive(from, buffer.data(), buffer.size(), waitMs);
        if (size == 0u)
            return false;
        in = {buffer.data(), buffer.data() + size};
        const uint32_t magic = in.get<uint32_t>();
        kind = in.get<Kind>();
        if (!in.ok || magic != kMagic)
        {
            kind = static_cast<Kind>(0xFF);
            in.ok = false;
        }
        return true;
    }

    void fail(std::string why)
    {
        s.failure = std::move(why);
        s.stage = Stage::Failed;
        s.connected = false;
        s.socket.close();
    }

    Person *person(int id)
    {
        for (Person &p : s.people)
            if (p.id == id)
                return &p;
        return nullptr;
    }
    Person *person(const NetAddress &address)
    {
        for (Person &p : s.people)
            if (p.id != s.myId && p.address == address)
                return &p;
        return nullptr;
    }

    // ---- The room ----------------------------------------------------------------------------------

    void sendWant(uint8_t which, const Incoming &block, const NetAddress &to)
    {
        std::vector<uint32_t> wanted;
        for (uint32_t i = 0; i < block.have.size() && wanted.size() < 48u; ++i)
            if (!block.have[i])
                wanted.push_back(i);
        Writer w(Kind::Want);
        w.put(which);
        w.put(static_cast<uint8_t>(wanted.size()));
        for (uint32_t i : wanted)
            w.put(i);
        send(w, to);
    }

    void giveChunks(Reader &in, const NetAddress &to)
    {
        const uint8_t which = in.get<uint8_t>();
        const Person *who = person(which);
        const std::vector<uint8_t> *block = which == 0u ? (s.isHost ? &s.cards : nullptr) : which == s.myId ? &s.mine : who ? &who->block : nullptr;
        for (uint8_t left = in.get<uint8_t>(); block && in.ok && left > 0; --left)
        {
            const uint32_t index = in.get<uint32_t>();
            const size_t at = static_cast<size_t>(index) * kChunk;
            if (!in.ok || at >= block->size())
                break;
            Writer w(Kind::Chunk);
            w.put(which);
            w.put(index);
            w.raw(block->data() + at, std::min(kChunk, block->size() - at));
            send(w, to);
        }
    }

    void takeChunk(Reader &in)
    {
        const uint8_t which = in.get<uint8_t>();
        const uint32_t index = in.get<uint32_t>();
        if (!in.ok)
            return;
        const size_t size = static_cast<size_t>(in.end - in.at);
        if (which == 0u)
        {
            if (!s.isHost)
                s.cardsIn.take(index, in.at, size);
            return;
        }
        Person *who = person(which);
        if (!who || which == s.myId || !who->block.empty())
            return;
        who->incoming.take(index, in.at, size);
        if (who->incoming.missing == 0u && !who->incoming.bytes.empty())
        {
            who->block = std::move(who->incoming.bytes);
            who->player = unpackPlayer(who->block);
            who->incoming.expect(0);
        }
    }

    Person newPerson(int id, const NetAddress &address)
    {
        Person p;
        p.id = id;
        p.address = address;
        p.incoming.expect(kPlayerSize);
        p.heard = Clock::now();
        return p;
    }

    Writer startPacket()
    {
        Writer w(Kind::Start);
        w.put(s.revision);
        w.put(static_cast<uint8_t>(s.delay));
        w.put(static_cast<uint8_t>(s.people.size()));
        for (const Person &p : s.people)
            w.put(static_cast<uint8_t>(p.id));
        return w;
    }

    void showSeats()
    {
        std::lock_guard<std::mutex> lock(s.statusMutex);
        s.status.seats = s.seats;
        s.status.line = s.line;
    }

    void begin()
    {
        const int count = static_cast<int>(s.people.size());
        s.streams.assign(static_cast<size_t>(count), Stream{});
        s.players.clear();
        for (int i = 0; i < count; ++i)
        {
            Person &p = s.people[static_cast<size_t>(i)];
            if (p.id == s.myId)
                s.me = i;
            s.streams[static_cast<size_t>(i)].until = static_cast<uint64_t>(s.delay) + 1u;
            p.has.fill(static_cast<uint64_t>(s.delay) + 1u);
            p.hashes.clear();
            p.bye = false;
            p.heard = Clock::now();
            s.players.push_back(p.player);
        }
        s.tick = 0;
        s.now = {kNeutral, kNeutral};
        s.hashes.fill({0u, 0u});
        s.seats = {0, 1};
        s.line.clear();
        for (int i = 2; i < count; ++i)
            s.line.push_back(i);
        s.commands.clear();
        s.match = MatchWatch();
        s.roomy = 0;
        s.trail = {};
        s.playing = s.connected = true;
        s.stage = Stage::Ready;
        int ping = 0;
        for (const Person &p : s.people)
            ping = s.isHost ? std::max(ping, p.ping) : p.id == s.myId ? p.ping : ping;
        {
            std::lock_guard<std::mutex> lock(s.statusMutex);
            s.status = {};
            s.status.online = true;
            s.status.ping = ping;
            s.status.delay = s.delay;
            s.status.me = s.me;
        }
        showSeats();
        std::fprintf(stderr, "[net] %s, %d people, this is %d, ping %d ms, delay %d\n", s.isHost ? "hosting" : "joined", count, s.me, ping, s.delay);
    }

    int firstDelay()
    {
        if (const char *fixed = std::getenv("PS2X_NET_DELAY"))
            return std::clamp(std::atoi(fixed), 1, 30);
        // Only where to start: adjust() finds what the line really needs.
        int slowest = 0;
        for (const Person &p : s.people)
            slowest = std::max(slowest, p.ping);
        return std::clamp(static_cast<int>((slowest * 0.5 + 8.0) / 16.7 + 0.999) + 1, 2, 10);
    }

    // ---- Playing -----------------------------------------------------------------------------------

    bool here(int k) { return k >= 0 && s.streams[static_cast<size_t>(k)].gone == kNever; }
    bool seated(int k) { return k >= 0 && (s.seats[0] == k || s.seats[1] == k); }
    // Those the game stands still for: the fighters, and the host for what only it decides.
    template <typename F>
    void forNeeded(F &&each)
    {
        for (int k = 0; k < static_cast<int>(s.streams.size()); ++k)
            if (here(k) && (k == 0 || seated(k)))
                each(k);
    }
    bool holds(int k, uint64_t tick)
    {
        const Stream &stream = s.streams[static_cast<size_t>(k)];
        return tick >= stream.gone || tick < stream.until;
    }

    void sendInputs()
    {
        s.sent = Clock::now();
        const int count = static_cast<int>(s.streams.size());
        Stream &own = s.streams[static_cast<size_t>(s.me)];
        own.stamp = static_cast<int64_t>(s.tick);
        for (int k = 0; k < count; ++k)
            own.view[static_cast<size_t>(k)] = static_cast<int16_t>(std::clamp<int64_t>(own.stamp - s.streams[static_cast<size_t>(k)].stamp, -30000, 30000));
        const auto &last = s.hashes[s.tick % s.hashes.size()];
        for (int to = 0; to < count; ++to)
        {
            if (to == s.me || !here(to))
                continue;
            Person &peer = s.people[static_cast<size_t>(to)];
            Writer w(Kind::Input);
            w.put(s.token);
            w.put(static_cast<uint8_t>(s.me));
            w.put(s.tick);
            w.put(last.first);
            w.put(last.second);
            for (const Stream &stream : s.streams)
            {
                w.put(stream.until);
                w.put(stream.gone);
            }
            for (int turn = 0; turn < count; ++turn)
            {
                const int k = (s.me + turn) % count; // one's own first
                const Stream &stream = s.streams[static_cast<size_t>(k)];
                uint64_t first = peer.has[static_cast<size_t>(k)];
                if (k == to || first > stream.until || (first == stream.until && k != s.me))
                    continue;
                if (stream.until > kRing - 64u)
                    first = std::max(first, stream.until - (kRing - 64u));
                const uint64_t steps = std::min<uint64_t>(stream.until - first, 40u);
                if (w.bytes.size() + 40u + steps * 7u > 1200u)
                    break;
                w.put(static_cast<uint8_t>(k));
                w.put(stream.stamp);
                for (int i = 0; i < count; ++i)
                {
                    w.put(stream.view[static_cast<size_t>(i)]);
                    w.put(stream.report[static_cast<size_t>(i)]);
                }
                w.put(first);
                w.put(static_cast<uint8_t>(steps));
                for (uint64_t i = first; i < first + steps; ++i)
                {
                    const Step &step = stream.steps[i % kRing];
                    w.put(step.pad);
                    w.put(step.command);
                }
            }
            send(w, peer.address);
        }
    }

    void sayBye()
    {
        Writer w(Kind::Bye);
        w.put(s.token);
        for (int i = 0; i < 3; ++i)
            for (const Person &p : s.people)
                if (p.id != s.myId && p.address.ip != 0u)
                    s.socket.send(p.address, w.bytes.data(), w.bytes.size());
    }

    void lose(const char *why)
    {
        if (!s.connected)
            return;
        std::fprintf(stderr, "[net] %s at blank %llu\n", why, static_cast<unsigned long long>(s.tick));
        s.connected = false;
        std::lock_guard<std::mutex> lock(s.statusMutex);
        s.status.lost = true;
        s.status.waitingFor = -1;
    }

    void compare(Person &peer)
    {
        while (!peer.hashes.empty() && peer.hashes.begin()->first <= s.tick)
        {
            const auto [t, h] = *peer.hashes.begin();
            peer.hashes.erase(peer.hashes.begin());
            const auto &own = s.hashes[t % s.hashes.size()];
            if (own.first != t)
                continue;
            ++s.checked;
            if (own.second == h)
                continue;
            std::lock_guard<std::mutex> lock(s.statusMutex);
            if (!s.status.diverged)
                std::fprintf(stderr, "[net] the games differ since blank %llu (piece %llu)\n", static_cast<unsigned long long>(t), static_cast<unsigned long long>(t % kSlices));
            s.status.diverged = true;
        }
    }

    // One packet, if any comes in time.
    bool takeInputs(int waitMs)
    {
        static std::vector<uint8_t> buffer;
        NetAddress from;
        Reader in{nullptr, nullptr};
        Kind kind{};
        if (!receive(from, buffer, in, kind, waitMs))
            return false;
        if (!in.ok)
            return true;
        const int count = static_cast<int>(s.streams.size());
        if (kind == Kind::State && s.isHost)
        {
            // It missed that the game started.
            if (person(from))
                send(startPacket(), from);
            return true;
        }
        if (kind == Kind::Start && !s.isHost && from == s.hostAddress)
        {
            send(Writer(Kind::Started), from);
            return true;
        }
        if (kind == Kind::Hello && s.isHost && !person(from))
        {
            Writer w(Kind::Refused);
            w.text("");
            w.put(uint8_t{2});
            s.socket.send(from, w.bytes.data(), w.bytes.size());
            return true;
        }
        if ((kind != Kind::Input && kind != Kind::Bye) || in.get<uint32_t>() != s.token || !in.ok)
            return true;
        if (kind == Kind::Bye)
        {
            if (Person *who = person(from))
            {
                who->bye = true;
                if (who == &s.people[0])
                    lose("the host left");
            }
            return true;
        }
        const int sender = in.get<uint8_t>();
        if (!in.ok || sender >= count || sender == s.me || !here(sender))
            return true;
        Person &peer = s.people[static_cast<size_t>(sender)];
        // They may reach this side another way than the host sees them.
        peer.address = from;
        peer.heard = Clock::now();
        in.get<uint64_t>();
        const uint64_t hashTick = in.get<uint64_t>(), hash = in.get<uint64_t>();
        for (int k = 0; k < count; ++k)
        {
            const uint64_t has = in.get<uint64_t>(), gone = in.get<uint64_t>();
            if (!in.ok)
                return true;
            peer.has[static_cast<size_t>(k)] = std::max(peer.has[static_cast<size_t>(k)], has);
            if (gone != kNever && !s.isHost)
            {
                if (k == s.me)
                {
                    lose("the others went on without this side");
                    return true;
                }
                s.streams[static_cast<size_t>(k)].gone = std::min(s.streams[static_cast<size_t>(k)].gone, gone);
            }
        }
        while (in.at < in.end)
        {
            const int k = in.get<uint8_t>();
            const int64_t stamp = in.get<int64_t>();
            std::array<int16_t, kRoom> view{};
            std::array<uint8_t, kRoom> report{};
            for (int i = 0; i < count; ++i)
            {
                view[static_cast<size_t>(i)] = in.get<int16_t>();
                report[static_cast<size_t>(i)] = in.get<uint8_t>();
            }
            const uint64_t first = in.get<uint64_t>();
            const int steps = in.get<uint8_t>();
            if (!in.ok || k >= count)
                return true;
            Stream &stream = s.streams[static_cast<size_t>(k)];
            if (k != s.me && stamp > stream.stamp)
            {
                stream.stamp = stamp;
                stream.view = view;
                stream.report = report;
            }
            for (uint64_t i = first; i < first + static_cast<uint64_t>(steps); ++i)
            {
                Step step;
                step.pad = in.get<Pad>();
                step.command = in.get<uint8_t>();
                if (in.ok && k != s.me && i == stream.until && i < s.tick + kRing - 64u)
                {
                    stream.steps[i % kRing] = step;
                    ++stream.until;
                }
            }
        }
        if (hashTick != 0u)
        {
            peer.hashes[hashTick] = hash;
            while (peer.hashes.size() > 600u)
                peer.hashes.erase(peer.hashes.begin());
            compare(peer);
        }
        return true;
    }

    // The host's: who does not answer any more is out, at the same blank for everybody.
    void hostDuties()
    {
        if (!s.isHost || !s.connected)
            return;
        const auto now = Clock::now();
        for (int k = 1; k < static_cast<int>(s.streams.size()); ++k)
        {
            Stream &stream = s.streams[static_cast<size_t>(k)];
            const Person &who = s.people[static_cast<size_t>(k)];
            if (!here(k))
                continue;
            const auto quiet = now - who.heard;
            const bool loading = stream.stamp < 120;
            const bool behind = s.streams[0].until > who.has[0] + 3600u;
            if (!behind && !(who.bye && quiet > std::chrono::milliseconds(400)) && quiet < std::chrono::seconds(loading ? 60 : 8))
                continue;
            // What the others got from them that did not come here yet will.
            bool more = false;
            for (int p = 1; p < static_cast<int>(s.people.size()); ++p)
                more = more || (p != k && here(p) && now - s.people[static_cast<size_t>(p)].heard < std::chrono::seconds(2) && s.people[static_cast<size_t>(p)].has[static_cast<size_t>(k)] > stream.until);
            if (more)
                continue;
            stream.gone = stream.until;
            s.commands.push_back(static_cast<uint8_t>(k + 1));
            std::fprintf(stderr, "[net] %d is gone from blank %llu (%s)\n", k, static_cast<unsigned long long>(stream.gone), who.bye ? "left" : behind ? "too far behind" : "no answer");
        }
    }

    bool waitFor(int k, const std::atomic<bool> &stop)
    {
        if (k < 0 || k == s.me || holds(k, s.tick))
            return true;
        const auto started = Clock::now();
        // The first wait lasts as long as the slowest machine takes to load.
        const auto patience = std::chrono::seconds(s.tick < 120u ? 75 : 12);
        bool told = false;
        while (s.connected && !holds(k, s.tick) && !stop.load(std::memory_order_acquire))
        {
            const auto now = Clock::now();
            hostDuties();
            if (!s.isHost && now - s.people[0].heard > patience)
                lose("no answer from the host");
            if (now - s.sent > std::chrono::milliseconds(8))
                sendInputs();
            if (!told && now - started > std::chrono::milliseconds(300))
            {
                told = true;
                std::lock_guard<std::mutex> lock(s.statusMutex);
                s.status.waitingFor = k;
            }
            takeInputs(4);
        }
        const auto spent = Clock::now() - started;
        if (spent > std::chrono::milliseconds(1))
        {
            ++s.waits;
            s.waited += spent;
            // One who only watches had better run a little later than wait each time.
            if (s.me != 0 && !seated(s.me))
                s.trail += std::min<Clock::duration>(spent, std::chrono::milliseconds(3));
        }
            if (told)
        {
            std::fprintf(stderr, "[net] blank %llu: waited %lld ms for %d\n", static_cast<unsigned long long>(s.tick), static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(spent).count()), k);
            std::lock_guard<std::mutex> lock(s.statusMutex);
            s.status.waitingFor = -1;
        }
        return s.connected;
    }

    // Each side's delay is its own affair: the pads travel with the blank they are for, so holding one back or sending
    // two changes when this side's buttons count but never what all compute. How many to take now: usually one.
    int adjust()
    {
        if (!s.connected || s.tick < 760u || s.tick % 240u != 0u || std::getenv("PS2X_NET_DELAY"))
            return 1;
        int slowest = 0;
        forNeeded([&](int k)
                  { if (k != s.me) slowest = std::max(slowest, static_cast<int>(s.streams[static_cast<size_t>(k)].report[static_cast<size_t>(s.me)])); });
        if (slowest == 0)
            return 1;
        const int now = static_cast<int>(static_cast<int64_t>(s.streams[static_cast<size_t>(s.me)].until) - static_cast<int64_t>(s.tick));
        const int needed = std::clamp((slowest + 3) / 4, 2, 20);
        if (needed > now)
        {
            s.roomy = 0;
            return 2;
        }
        // Shorter only when it stays that way.
        s.roomy = needed < now ? s.roomy + 1 : 0;
        if (s.roomy < 2)
            return 1;
        s.roomy = 0;
        return 0;
    }

    // Measured against each one's clock, so that a slow machine is not taken for a slow line. The slowest one in twenty
    // are left out: waiting for those now and then is better than feeling them all the time.
    void measureLag()
    {
        for (int k = 0; k < static_cast<int>(s.streams.size()); ++k)
        {
            if (k == s.me || !here(k))
                continue;
            Stream &stream = s.streams[static_cast<size_t>(k)];
            const double seen = static_cast<double>(static_cast<int64_t>(s.tick) - stream.stamp);
            stream.offset += ((seen - stream.view[static_cast<size_t>(s.me)]) * 0.5 - stream.offset) * 0.05;
            if (s.tick < 480u) // loading comes first
                continue;
            stream.lags[stream.lagCount++] = static_cast<int>(std::clamp((seen - stream.offset) * 4.0, 1.0, 240.0));
            if (stream.lagCount < stream.lags.size())
                continue;
            stream.lagCount = 0;
            std::array<int, 240> sorted = stream.lags;
            std::nth_element(sorted.begin(), sorted.begin() + 228, sorted.end());
            s.streams[static_cast<size_t>(s.me)].report[static_cast<size_t>(k)] = static_cast<uint8_t>(sorted[228]);
        }
    }

    // ---- Seats: the same on every machine at the same blank ----

    void seatNext(size_t seat)
    {
        s.seats[seat] = -1;
        if (s.line.empty())
            return;
        s.seats[seat] = s.line.front();
        s.line.erase(s.line.begin());
    }

    void takeOut(int k)
    {
        s.line.erase(std::remove(s.line.begin(), s.line.end(), k), s.line.end());
        for (size_t seat = 0; seat < 2u; ++seat)
            if (s.seats[seat] == k)
                seatNext(seat);
        {
            std::lock_guard<std::mutex> lock(s.statusMutex);
            s.status.gone[static_cast<size_t>(k)] = true;
            s.status.lastLeft = k;
            ++s.status.left;
        }
        showSeats();
        std::fprintf(stderr, "[net] blank %llu: %d is out; seats %d %d\n", static_cast<unsigned long long>(s.tick), k, s.seats[0], s.seats[1]);
    }

    void decide(MatchWatch::Result result)
    {
        const int winner = result == MatchWatch::kDraw ? -1 : s.seats[static_cast<size_t>(result)];
        const int loser = result == MatchWatch::kDraw ? -1 : s.seats[static_cast<size_t>(1 - result)];
        {
            std::lock_guard<std::mutex> lock(s.statusMutex);
            NetSession::Status &t = s.status;
            t.streak = winner >= 0 ? (winner == t.winner ? t.streak + 1 : 1) : 0;
            t.winner = winner;
            t.loser = loser;
            if (winner >= 0)
                ++t.wins[static_cast<size_t>(winner)];
            ++t.decided;
        }
        if (winner >= 0 && loser >= 0 && !s.line.empty())
        {
            s.line.push_back(loser);
            seatNext(static_cast<size_t>(1 - result));
        }
        showSeats();
        std::fprintf(stderr, "[net] blank %llu: %d won over %d; seats %d %d\n", static_cast<unsigned long long>(s.tick), winner, loser, s.seats[0], s.seats[1]);
    }

    // ---- Tests -------------------------------------------------------------------------------------

    // PS2X_SESSION_SCRIPT=<file> plays without anybody: lines of "blank port buttons blanks", buttons in hex as the
    // pad reports them pressed. PS2X_SESSION_HASH=<file> writes the hash of memory every 64 blanks,
    // PS2X_SESSION_DUMP=<blank>:<file> memory itself.
    struct Script
    {
        bool on = false, unpaced = false;
        struct Press
        {
            uint64_t from, to;
            int port;
            uint16_t buttons;
        };
        std::vector<Press> presses;
        std::FILE *hashes = nullptr;
        uint64_t dumpAt = 0, stopAt = 0;
        std::string dumpTo;
        Script()
        {
            unpaced = std::getenv("PS2X_SESSION_UNPACED") != nullptr;
            if (const char *file = std::getenv("PS2X_SESSION_SCRIPT"))
            {
                on = true;
                std::ifstream in(file);
                uint64_t at, length;
                int port;
                std::string buttons;
                while (in >> at >> port >> buttons >> length)
                    presses.push_back({at, at + length, port, static_cast<uint16_t>(std::stoul(buttons, nullptr, 16))});
            }
            if (const char *file = std::getenv("PS2X_SESSION_HASH"))
                hashes = std::fopen(file, "w");
            if (const char *stop = std::getenv("PS2X_SESSION_STOP"))
                stopAt = std::strtoull(stop, nullptr, 10);
            if (const char *dump = std::getenv("PS2X_SESSION_DUMP"))
            {
                dumpAt = std::strtoull(dump, nullptr, 10);
                dumpTo = std::strchr(dump, ':') ? std::strchr(dump, ':') + 1 : "ram.bin";
            }
        }
        Pad pad(uint64_t tick, int port) const
        {
            uint16_t pressed = 0;
            for (const Press &p : presses)
                if (p.port == port && tick >= p.from && tick < p.to)
                    pressed |= p.buttons;
            Pad out = kNeutral;
            out[0] = static_cast<uint8_t>(~pressed & 0xFFu);
            out[1] = static_cast<uint8_t>(~pressed >> 8u);
            return out;
        }
    };
    const Script &script()
    {
        static const Script instance;
        return instance;
    }
}

const char *NetSession::version()
{
    return BR4_VERSION;
}

std::vector<std::string> NetSession::localAddresses()
{
    return UdpSocket::addresses();
}

void NetSession::setPlayer(const Player &player)
{
    s.mine = packPlayer(player);
}

void NetSession::setUnlocked(bool everybody) { s.wantsAll = s.all = everybody; }
bool NetSession::unlocked() { return Replay::playing() ? Replay::played().all : s.all; }
void NetSession::setWide(bool wide) { s.wantsWide = s.wide = wide; }
bool NetSession::wide()
{
    static const char *const test = std::getenv("PS2X_WIDE");
    return test ? *test != '0' : Replay::playing() ? Replay::played().wide : s.wide;
}

bool NetSession::watch(const std::string &file, int fight, const std::string &scratch)
{
    return Replay::open(fs::path(std::u8string(file.begin(), file.end())), fight, scratch) && unpackCards(Replay::played().cards, scratch);
}

void NetSession::starting(const std::string &cards)
{
    // For tests: PS2X_REPLAY_KEEP=<folder>, PS2X_REPLAY_OPEN=<fight>:<file> with the cards going to PS2X_REPLAY_CARDS.
    if (const char *keep = std::getenv("PS2X_REPLAY_KEEP"))
        Replay::keep(keep, 20);
    if (const char *open = std::getenv("PS2X_REPLAY_OPEN"); open && std::strchr(open, ':') && std::getenv("PS2X_REPLAY_CARDS"))
        std::fprintf(stderr, "[replay] opened: %d\n", watch(std::strchr(open, ':') + 1, std::atoi(open), std::getenv("PS2X_REPLAY_CARDS")));
    if (!Replay::recording())
        return;
    Replay::Start start;
    start.epoch = s.playing ? s.epoch : static_cast<int64_t>(std::time(nullptr));
    if (!s.playing)
        s.epoch = start.epoch;
    start.all = s.all;
    start.wide = wide();
    start.room = s.playing;
    if (s.playing)
        for (const Player &p : s.players)
            start.names.push_back(p.name);
    else
        start.names.push_back(unpackPlayer(s.mine).name);
    start.cards = s.playing ? (s.isHost ? s.cards : s.cardsIn.bytes) : packCards(fs::path(cards));
    Replay::begin(start);
}

namespace
{
    // This side's own entry.
    Person myself(int id)
    {
        Person p = newPerson(id, {});
        p.block = s.mine;
        p.player = unpackPlayer(s.mine);
        p.ready = true;
        return p;
    }
}

bool NetSession::host(uint16_t port, const std::string &cards, const std::string &scratch)
{
    cancel();
    s.failure.clear();
    if (s.mine.empty())
        s.mine = packPlayer({});
    if (!s.socket.open(port))
    {
        s.stage = Stage::Failed;
        s.failure = Words::tr("No se pudo abrir el puerto ") + std::to_string(port) + Words::tr(". ¿Hay otra copia del juego abierta?");
        return false;
    }
    s.isHost = true;
    s.scratch = scratch;
    s.token = std::random_device{}() | 1u;
    s.myId = 1;
    s.nextId = 2;
    s.people.push_back(myself(1));
    std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
    s.epoch = _mkgmtime(&local);
#else
    localtime_r(&now, &local);
    s.epoch = timegm(&local);
#endif
    s.cards = packCards(cards);
    s.cardsHash = hashBytes(s.cards.data(), s.cards.size());
    if (!unpackCards(s.cards, scratch))
    {
        fail("No se pudo preparar la tarjeta de memoria.");
        return false;
    }
    s.cardsReady = true;
    s.stage = Stage::Room;
    return true;
}

bool NetSession::join(const std::string &address, const std::string &scratch)
{
    cancel();
    s.failure.clear();
    if (s.mine.empty())
        s.mine = packPlayer({});
    std::string name = address;
    name.erase(std::remove_if(name.begin(), name.end(), [](unsigned char c) { return c <= ' '; }), name.end());
    uint16_t port = kDefaultPort;
    if (const size_t colon = name.rfind(':'); colon != std::string::npos)
    {
        port = static_cast<uint16_t>(std::atoi(name.c_str() + colon + 1));
        name.erase(colon);
    }
    if (name.empty() || port == 0u || !UdpSocket::resolve(name, port, s.hostAddress))
    {
        s.stage = Stage::Failed;
        s.failure = "No encuentro esa dirección. Debe ser como 192.168.1.20.";
        return false;
    }
    if (!s.socket.open(0u))
    {
        s.stage = Stage::Failed;
        s.failure = "Windows no permitió abrir la conexión.";
        return false;
    }
    s.isHost = false;
    s.scratch = scratch;
    s.began = Clock::now();
    s.stage = Stage::Connecting;
    return true;
}

void NetSession::cancel()
{
    if (s.connected || (s.isHost && s.stage == Stage::Room))
        sayBye();
    s.socket.close();
    s.all = s.wantsAll;
    s.wide = s.wantsWide;
    s.isHost = s.connected = s.playing = s.starting = s.cardsReady = false;
    s.stage = Stage::Idle;
    s.people.clear();
    s.myId = 0;
    s.revision = 1;
    s.cards.clear();
    s.cardsIn.expect(0);
    s.pings.clear();
    s.pinged.clear();
    trouble().queue.clear();
}

std::string NetSession::error()
{
    return s.failure;
}

float NetSession::progress()
{
    if (!s.connected && !s.isHost)
        return 0.0f;
    float done = s.isHost || s.cardsReady ? 1.0f : s.cardsIn.done(), parts = 1.0f;
    for (const Person &p : s.people)
    {
        done += p.block.empty() ? p.incoming.done() : 1.0f;
        parts += 1.0f;
    }
    return done / parts;
}

std::vector<NetSession::Member> NetSession::members()
{
    std::vector<Member> out;
    for (size_t i = 0; i < s.people.size(); ++i)
    {
        const Person &p = s.people[i];
        out.push_back({p.id, p.player, p.id == s.myId, i == 0u, !p.block.empty(), p.ready, p.ping});
    }
    return out;
}

bool NetSession::canStart()
{
    if (!s.isHost || s.stage != Stage::Room || s.starting || s.people.size() < 2u)
        return false;
    return std::all_of(s.people.begin(), s.people.end(), [](const Person &p) { return p.ready && !p.block.empty(); });
}

void NetSession::start()
{
    if (!canStart())
        return;
    s.delay = firstDelay();
    s.starting = true;
    s.began = Clock::now();
}

const std::vector<NetSession::Player> &NetSession::people() { return s.players; }

namespace
{
    void hostHears(const NetAddress &from, Reader &in, Kind kind)
    {
        Person *who = person(from);
        if (who)
            who->heard = Clock::now();
        switch (kind)
        {
        case Kind::Hello:
        {
            const uint16_t protocol = in.get<uint16_t>();
            const std::string theirs = in.text();
            const bool same = in.ok && protocol == kProtocol && theirs == NetSession::version();
            if (!same || (!who && (s.starting || s.people.size() >= static_cast<size_t>(kRoom))))
            {
                Writer w(Kind::Refused);
                w.text(same ? "" : NetSession::version());
                w.put(static_cast<uint8_t>(s.starting ? 2 : 1));
                send(w, from);
                if (!same)
                    s.failure = Words::tr("Alguien quiso entrar con la versión ") + theirs + Words::tr(" y aquí es la ") + NetSession::version() + Words::tr(". Deben tener la misma.");
                break;
            }
            if (!who)
            {
                s.failure.clear();
                if (s.nextId > 250)
                    break;
                s.people.push_back(newPerson(s.nextId++, from));
                who = &s.people.back();
                ++s.revision;
            }
            Writer w(Kind::Welcome);
            w.put(static_cast<uint8_t>(who->id));
            w.put(s.token);
            w.put(s.epoch);
            w.put(static_cast<uint32_t>(s.cards.size()));
            w.put(s.cardsHash);
            w.put(static_cast<uint8_t>((s.all ? 1 : 0) | (s.wide ? 2 : 0)));
            send(w, from);
            break;
        }
        case Kind::State:
            if (who)
            {
                const uint8_t revision = in.get<uint8_t>(), ready = in.get<uint8_t>();
                const uint16_t ping = in.get<uint16_t>();
                if (in.ok)
                {
                    who->ready = ready != 0u && revision == s.revision;
                    who->ping = ping;
                }
            }
            break;
        case Kind::Started:
            if (who)
                who->started = true;
            break;
        case Kind::Bye:
            if (who && in.get<uint32_t>() == s.token)
            {
                s.people.erase(s.people.begin() + (who - s.people.data()));
                ++s.revision;
            }
            break;
        default:
            break;
        }
    }

    void hostWorks()
    {
        const auto now = Clock::now();
        for (size_t i = 1; i < s.people.size();)
            if (now - s.people[i].heard > std::chrono::seconds(8) && !s.starting)
            {
                s.people.erase(s.people.begin() + static_cast<ptrdiff_t>(i));
                ++s.revision;
            }
            else
                ++i;
        for (Person &p : s.people)
            if (p.id != s.myId && p.block.empty() && now - p.asked > std::chrono::milliseconds(25))
            {
                p.asked = now;
                sendWant(static_cast<uint8_t>(p.id), p.incoming, p.address);
            }
        if (now - s.told > std::chrono::milliseconds(150))
        {
            s.told = now;
            Writer w(Kind::Roster);
            w.put(s.revision);
            w.put(static_cast<uint8_t>(s.people.size()));
            for (const Person &p : s.people)
            {
                w.put(static_cast<uint8_t>(p.id));
                w.put(p.address.ip);
                w.put(p.address.port);
                w.put(static_cast<uint8_t>(p.ready ? 1 : 0));
                w.put(static_cast<uint16_t>(p.ping));
            }
            for (const Person &p : s.people)
                if (p.id != s.myId)
                    send(w, p.address);
        }
        if (!s.starting)
            return;
        const bool all = std::all_of(s.people.begin(), s.people.end(), [](const Person &p) { return p.id == s.myId || p.started; });
        if (all || now - s.began > std::chrono::seconds(6))
        {
            begin();
            return;
        }
        if (now - s.startSent > std::chrono::milliseconds(40))
        {
            s.startSent = now;
            for (const Person &p : s.people)
                if (p.id != s.myId && !p.started)
                    send(startPacket(), p.address);
        }
    }

    void guestHears(const NetAddress &from, Reader &in, Kind kind)
    {
        if (!(from == s.hostAddress))
            return;
        s.heard = Clock::now();
        switch (kind)
        {
        case Kind::Refused:
        {
            const std::string theirs = in.text();
            const uint8_t why = in.get<uint8_t>();
            fail(!theirs.empty() ? Words::tr("La sala tiene la versión ") + theirs + Words::tr(" y tú la ") + NetSession::version() + Words::tr(". Deben tener la misma.")
                 : why == 2u     ? "Ya empezaron a jugar. Pide que vuelvan a crear la sala."
                                 : "La sala está llena.");
            break;
        }
        case Kind::Welcome:
        {
            if (s.connected)
                break;
            const int id = in.get<uint8_t>();
            const uint32_t token = in.get<uint32_t>();
            const int64_t epoch = in.get<int64_t>();
            const uint32_t size = in.get<uint32_t>();
            const uint64_t hash = in.get<uint64_t>();
            const uint8_t flags = in.get<uint8_t>();
            if (!in.ok || size > (32u << 20u))
                break;
            s.myId = id;
            s.token = token;
            s.epoch = epoch;
            s.cardsHash = hash;
            s.all = (flags & 1u) != 0u;
            s.wide = (flags & 2u) != 0u;
            s.cardsIn.expect(size);
            s.connected = true;
            s.stage = Stage::Room;
            s.revision = 0;
            break;
        }
        case Kind::Roster:
        {
            if (!s.connected)
                break;
            const uint8_t revision = in.get<uint8_t>(), count = in.get<uint8_t>();
            std::vector<Person> people;
            bool me = false;
            for (int i = 0; i < count; ++i)
            {
                const int id = in.get<uint8_t>();
                NetAddress address;
                address.ip = in.get<uint32_t>();
                address.port = in.get<uint16_t>();
                const bool ready = in.get<uint8_t>() != 0u;
                const int ping = in.get<uint16_t>();
                if (i == 0)
                    address = s.hostAddress;
                Person *known = person(id);
                Person p = known ? *known : id == s.myId ? myself(id) : newPerson(id, address);
                p.address = address;
                p.ready = ready;
                p.ping = ping;
                me = me || id == s.myId;
                people.push_back(std::move(p));
            }
            if (!in.ok || people.empty() || people.size() > static_cast<size_t>(kRoom))
                break;
            if (!me)
            {
                fail("Se perdió la conexión con la sala.");
                break;
            }
            s.people = std::move(people);
            s.revision = revision;
            break;
        }
        case Kind::Start:
        {
            const uint8_t revision = in.get<uint8_t>();
            const int delay = in.get<uint8_t>();
            const size_t count = in.get<uint8_t>();
            bool same = in.ok && revision == s.revision && count == s.people.size() && s.cardsReady;
            for (size_t i = 0; i < count && same; ++i)
                same = in.get<uint8_t>() == s.people[i].id && !s.people[i].block.empty();
            if (!same || !in.ok)
                break;
            for (int i = 0; i < 2; ++i)
                send(Writer(Kind::Started), s.hostAddress);
            s.delay = std::clamp(delay, 1, 30);
            begin();
            break;
        }
        case Kind::Bye:
            if (in.get<uint32_t>() == s.token)
                fail("El anfitrión cerró la sala.");
            break;
        case Kind::Pong:
        {
            const uint32_t id = in.get<uint32_t>();
            if (const auto it = s.pinged.find(id); it != s.pinged.end())
            {
                s.pings.push_back(static_cast<int>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - it->second).count()));
                s.pinged.erase(it);
                if (s.pings.size() > 15u)
                    s.pings.erase(s.pings.begin());
            }
            break;
        }
        default:
            break;
        }
    }

    void guestWorks()
    {
        const auto now = Clock::now();
        if (!s.connected)
        {
            if (now - s.began > std::chrono::seconds(20))
                fail("La sala no responde. Revisen que esté creada, la dirección y el cortafuegos de Windows.");
            else if (now - s.hello > std::chrono::milliseconds(300))
            {
                s.hello = now;
                Writer w(Kind::Hello);
                w.put(kProtocol);
                w.text(NetSession::version());
                send(w, s.hostAddress);
            }
            return;
        }
        if (now - s.heard > std::chrono::seconds(10))
        {
            fail("Se perdió la conexión con la sala.");
            return;
        }
        if (!s.cardsReady && s.cardsIn.missing == 0u)
        {
            if (hashBytes(s.cardsIn.bytes.data(), s.cardsIn.bytes.size()) != s.cardsHash || !unpackCards(s.cardsIn.bytes, s.scratch))
            {
                fail("La tarjeta de memoria llegó dañada. Vuelve a intentarlo.");
                return;
            }
            s.cardsReady = true;
        }
        bool complete = s.cardsReady && s.revision != 0u;
        for (const Person &p : s.people)
            complete = complete && !p.block.empty();
        if (!complete && now - s.wanted > std::chrono::milliseconds(20))
        {
            s.wanted = now;
            if (!s.cardsReady)
                sendWant(0, s.cardsIn, s.hostAddress);
            else
                for (Person &p : s.people)
                    if (p.block.empty())
                    {
                        sendWant(static_cast<uint8_t>(p.id), p.incoming, s.hostAddress);
                        break;
                    }
        }
        if (now - s.pingedAt > std::chrono::milliseconds(s.pings.size() < 8u ? 60 : 400))
        {
            s.pingedAt = now;
            Writer w(Kind::Ping);
            w.put(++s.pingId);
            s.pinged[s.pingId] = now;
            send(w, s.hostAddress);
        }
        if (now - s.told > std::chrono::milliseconds(120))
        {
            s.told = now;
            std::vector<int> sorted = s.pings;
            std::sort(sorted.begin(), sorted.end());
            const int ping = sorted.empty() ? 0 : std::max(1, sorted[sorted.size() / 2u] / 1000);
            Writer w(Kind::State);
            w.put(s.revision);
            w.put(static_cast<uint8_t>(complete && s.pings.size() >= 5u ? 1 : 0));
            w.put(static_cast<uint16_t>(std::min(ping, 60000)));
            send(w, s.hostAddress);
        }
    }
}

NetSession::Stage NetSession::poll()
{
    if (s.stage == Stage::Ready)
    {
        // The game is about to start here. What the others already send is kept for then.
        for (int i = 0; i < 50 && s.connected && takeInputs(0); ++i)
        {
        }
        return s.stage;
    }
    std::vector<uint8_t> buffer;
    NetAddress from;
    Reader in{nullptr, nullptr};
    Kind kind{};
    for (int packets = 0; packets < 400 && (s.stage == Stage::Connecting || s.stage == Stage::Room) && receive(from, buffer, in, kind, 0); ++packets)
    {
        if (!in.ok)
            continue;
        const bool known = s.isHost ? person(from) != nullptr : from == s.hostAddress;
        if (kind == Kind::Want && known)
            giveChunks(in, from);
        else if (kind == Kind::Chunk && known)
        {
            takeChunk(in);
            s.heard = Clock::now();
        }
        else if (kind == Kind::Ping && known)
        {
            Writer w(Kind::Pong);
            w.put(in.get<uint32_t>());
            send(w, from);
        }
        else if (s.isHost)
            hostHears(from, in, kind);
        else
            guestHears(from, in, kind);
    }
    if (s.stage == Stage::Room && s.isHost)
        hostWorks();
    else if (s.stage == Stage::Room || s.stage == Stage::Connecting)
        guestWorks();
    return s.stage;
}

bool NetSession::active()
{
    return s.playing || script().on || Replay::playing() || Replay::recording();
}

bool NetSession::online()
{
    return s.playing;
}

bool NetSession::unpaced()
{
    return script().unpaced || Replay::skipping();
}

const Pad &NetSession::pad(int port)
{
    return s.now[port & 1];
}

void NetSession::verticalBlank(uint64_t tick, uint8_t *ram, size_t ramSize, const std::function<Pad(int)> &sample, const std::atomic<bool> &stop)
{
    blank(tick, ram, ramSize, sample, stop);
    Replay::blank(tick, s.now, ram, ramSize, s.playing ? s.seats : std::array<int, 2>{0, 1});
}

void NetSession::blank(uint64_t tick, uint8_t *ram, size_t ramSize, const std::function<Pad(int)> &sample, const std::atomic<bool> &stop)
{
    s.tick = tick;
    const Script &test = script();
    if (test.on)
    {
        static MatchWatch watch; // apart from the session's own
        static bool was = false;
        const auto r = watch.look(ram, ramSize);
        if (watch.fighting() != was || r != MatchWatch::kNone)
            std::fprintf(stderr, "[match] blank %llu fighting %d lost %d-%d result %d\n", static_cast<unsigned long long>(tick), watch.fighting(), watch.lost(0), watch.lost(1), static_cast<int>(r));
        was = watch.fighting();
    }
    if (test.hashes && tick % 64u == 0u)
    {
        std::fprintf(test.hashes, "%llu", static_cast<unsigned long long>(tick));
        for (size_t at = 0; at < ramSize; at += ramSize / 32u)
            std::fprintf(test.hashes, " %08x", static_cast<uint32_t>(hashBytes(ram + at, ramSize / 32u)));
        std::fprintf(test.hashes, "\n");
        std::fflush(test.hashes);
    }
    if (test.dumpAt != 0u && tick == test.dumpAt)
        std::ofstream(test.dumpTo, std::ios::binary).write(reinterpret_cast<const char *>(ram), static_cast<std::streamsize>(ramSize));
    // PS2X_SESSION_SNAP=<every>:<folder> all of memory, again and again.
    static const char *const snap = std::getenv("PS2X_SESSION_SNAP");
    if (snap && tick % std::max<uint64_t>(std::strtoull(snap, nullptr, 10), 1u) == 0u && std::strchr(snap, ':'))
        std::ofstream(std::string(std::strchr(snap, ':') + 1) + "/" + std::to_string(tick), std::ios::binary).write(reinterpret_cast<const char *>(ram), static_cast<std::streamsize>(ramSize));
    // PS2X_SESSION_POKE=<blank>:<address>:<byte>:<count>[,...], all but the first and last in hex.
    static const char *const poke = std::getenv("PS2X_SESSION_POKE");
    for (const char *p = poke; p && *p;)
    {
        unsigned long long when = 0, address = 0, value = 0, count = 0;
        if (std::sscanf(p, "%llu:%llx:%llx:%llu", &when, &address, &value, &count) == 4 && when == tick && address + count <= ramSize)
            std::memset(ram + address, static_cast<int>(value), static_cast<size_t>(count));
        p = std::strchr(p, ',');
        if (p)
            ++p;
    }
    if (test.stopAt != 0u && tick >= test.stopAt)
    {
        if (s.playing)
            std::fprintf(stderr, "[net] reached blank %llu: %llu checks, %s, waited %llu times for %lld ms, delay %d\n", static_cast<unsigned long long>(tick), static_cast<unsigned long long>(s.checked),
                         s.status.diverged ? "DIFFERENT" : "equal", static_cast<unsigned long long>(s.waits), static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(s.waited).count()), s.delay);
        for (int i = 0; i < 300 && s.connected; ++i)
        {
            // The others may still need the last ones.
            sendInputs();
            takeInputs(10);
        }
        std::_Exit(0);
    }

    MatchWatch::Result result = s.match.look(ram, ramSize);
    // PS2X_SESSION_DECIDE=<every>: fights that end by themselves, each side in turn.
    static const uint64_t every = std::getenv("PS2X_SESSION_DECIDE") ? std::strtoull(std::getenv("PS2X_SESSION_DECIDE"), nullptr, 10) : 0u;
    if (every != 0u && tick % every == 0u)
        result = tick / every % 3u == 0u ? MatchWatch::kSecond : MatchWatch::kFirst;
    if (!s.playing)
    {
        if (Replay::playing())
            s.now = Replay::pads(tick);
        else if (test.on)
            s.now = {test.pad(tick, 0), test.pad(tick, 1)};
        else
            s.now = {sample(0), sample(1)};
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s.statusMutex);
        s.status.fighting = s.match.fighting();
    }
    if (result != MatchWatch::kNone)
        decide(result);

    const size_t slice = ramSize / kSlices;
    s.hashes[tick % s.hashes.size()] = {tick, hashBytes(ram + (tick % kSlices) * slice, slice)};

    Stream &own = s.streams[static_cast<size_t>(s.me)];
    for (int count = adjust(); count > 0; --count)
    {
        Step step;
        step.pad = test.on ? test.pad(own.until, s.me) : sample(-1);
        if (s.isHost && !s.commands.empty())
        {
            step.command = s.commands.front();
            s.commands.pop_front();
        }
        own.steps[own.until % kRing] = step;
        ++own.until;
    }
    if (const int now = static_cast<int>(own.until - tick) - 1; now != s.delay)
    {
        std::fprintf(stderr, "[net] delay %d -> %d at blank %llu\n", s.delay, now, static_cast<unsigned long long>(tick));
        s.delay = now;
        std::lock_guard<std::mutex> lock(s.statusMutex);
        s.status.delay = now;
    }
    if (s.connected)
    {
        sendInputs();
        while (takeInputs(0))
        {
        }
        hostDuties();
        measureLag();
        for (Person &p : s.people)
            compare(p);
        // What the host decided first: it may change who sits.
        if (waitFor(0, stop) && holds(0, tick) && tick < s.streams[0].until)
            if (const int gone = s.streams[0].steps[tick % kRing].command; gone >= 2 && gone <= static_cast<int>(s.streams.size()))
                takeOut(gone - 1);
        waitFor(s.seats[0], stop);
        waitFor(s.seats[1], stop);
    }
    for (size_t seat = 0; seat < 2u; ++seat)
    {
        const int k = s.seats[seat];
        s.now[seat] = kNeutral;
        if (k >= 0 && tick < s.streams[static_cast<size_t>(k)].until && tick < s.streams[static_cast<size_t>(k)].gone)
            s.now[seat] = s.streams[static_cast<size_t>(k)].steps[tick % kRing].pad;
    }
}

std::chrono::nanoseconds NetSession::hold()
{
    if (!s.connected || s.streams.empty())
        return {};
    if (s.me != 0 && !seated(s.me))
    {
        // Watching: as late as it takes for everything to be here, and no later.
        uint64_t until = kNever;
        forNeeded([&](int k) { until = std::min(until, s.streams[static_cast<size_t>(k)].until); });
        if (until != kNever && until > s.tick + 24u)
        {
            s.trail = {};
            return -std::chrono::milliseconds(6);
        }
        const auto extra = std::min<Clock::duration>(s.trail, std::chrono::milliseconds(4));
        s.trail = {};
        return extra;
    }
    double ahead = 0.0;
    forNeeded([&](int k) { if (k != s.me) ahead = std::max(ahead, s.streams[static_cast<size_t>(k)].offset); });
    if (ahead < 0.4)
        return {};
    return std::chrono::microseconds(static_cast<int64_t>(std::min(ahead, 3.0) * 500.0));
}

std::time_t NetSession::clock()
{
    // Tests all run on the same day.
    const int64_t from = Replay::playing() ? Replay::played().epoch : s.playing || Replay::recording() ? s.epoch : 1072915200;
    return static_cast<std::time_t>(from + static_cast<int64_t>(s.tick / 60u));
}

void NetSession::clock(std::tm &out)
{
    const std::time_t now = clock();
#if defined(_WIN32)
    gmtime_s(&out, &now);
#else
    gmtime_r(&now, &out);
#endif
}

void NetSession::finish()
{
    Replay::end();
    cancel();
}

NetSession::Status NetSession::status()
{
    std::lock_guard<std::mutex> lock(s.statusMutex);
    return s.status;
}
