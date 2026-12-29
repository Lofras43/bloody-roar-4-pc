#include "ps2x/iop/iop_clock.h"
#include "../iop_service.h"
#include "../rpc_reply.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kCdInitSid = 0x80000592u;
        constexpr uint32_t kCdScmdSid = 0x80000593u;
        constexpr uint32_t kCdNcmdSid = 0x80000595u;
        constexpr uint32_t kCdPoffSid = 0x80000596u;
        constexpr uint32_t kCdSearchFileSid = 0x80000597u;
        constexpr uint32_t kCdDiskReadySid = 0x8000059Au;
        constexpr uint32_t kCdDiskReady2Sid = 0x8000059Cu;

        constexpr uint32_t kCdSectorSize = 2048u;
        constexpr uint32_t kPseudoLbnStart = 0x00100000u;
        constexpr uint32_t kMaxTransferBytes = 0x00100000u;

        constexpr int32_t kCdvdComplete = 2;
        constexpr int32_t kCdvdStatusRead = 6;
        constexpr int32_t kCdvdTypePs2Dvd = 0x14;

        enum class NCmd : uint32_t
        {
            Read = 0x01,
            CddaRead = 0x02,
            DvdRead = 0x03,
            GetToc = 0x04,
            Seek = 0x05,
            Standby = 0x06,
            Stop = 0x07,
            Pause = 0x08,
            Stream = 0x09,
            CddaStream = 0x0A,
            ReadKey = 0x0B,
            NCmd = 0x0C,
            ReadIopMem = 0x0D,
            DiskReady = 0x0E,
            ReadChain = 0x0F,
        };

        enum class SCmd : uint32_t
        {
            ReadClock = 0x01,
            WriteClock = 0x02,
            GetDiskType = 0x03,
            GetError = 0x04,
            TrayReq = 0x05,
            Apply = 0x0B,
            Status = 0x0C,
            CtrlAdOut = 0x15,
            Break = 0x16,
            ForbidDvdp = 0x18,
            AutoAdjustCtrl = 0x19,
            ForbidRead = 0x1C,
            SpinCtrl = 0x1D,
            BootCertify = 0x1E,
            CancelPowerOff = 0x1F,
            BlueLedCtrl = 0x20,
            PowerOff = 0x21,
            MMode = 0x22,
            SetThreadPriority = 0x23,
        };

        enum class StreamCommand : uint32_t
        {
            Start = 1,
            Read = 2,
            Stop = 3,
            Seek = 4,
            Init = 5,
            Stat = 6,
            Pause = 7,
            Resume = 8,
            SeekF = 9,
        };

        uint8_t toBcd(uint32_t value)
        {
            const uint32_t clamped = value % 100u;
            return static_cast<uint8_t>(((clamped / 10u) << 4) | (clamped % 10u));
        }

        uint32_t readLe32(const uint8_t *data)
        {
            return static_cast<uint32_t>(data[0]) |
                   (static_cast<uint32_t>(data[1]) << 8) |
                   (static_cast<uint32_t>(data[2]) << 16) |
                   (static_cast<uint32_t>(data[3]) << 24);
        }

        void writeLe32(uint8_t *data, uint32_t value)
        {
            data[0] = static_cast<uint8_t>(value & 0xFFu);
            data[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
            data[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
            data[3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
        }

        bool plausibleGuestAddress(uint32_t address)
        {
            const uint32_t normalized = address & 0x1FFFFFFFu;
            return normalized >= 0x10000u && normalized < 0x02000000u;
        }

        std::string sanitizePath(std::string_view path)
        {
            std::string out(path);
            for (char &ch : out)
            {
                if (ch < 0x20 || ch == 0x7F)
                {
                    ch = '.';
                }
            }
            return out;
        }

        std::string guestCString(const std::vector<uint8_t> &buffer, size_t offset, size_t maxLength)
        {
            std::string out;
            if (offset >= buffer.size())
            {
                return out;
            }
            const size_t limit = std::min(buffer.size(), offset + maxLength);
            for (size_t i = offset; i < limit; ++i)
            {
                const char ch = static_cast<char>(buffer[i]);
                if (ch == '\0')
                {
                    break;
                }
                out.push_back(ch);
            }
            return out;
        }

        class CdvdfsvService final : public IopService
        {
        public:
            explicit CdvdfsvService(IopHost &host) : m_host(host) {}

            [[nodiscard]] std::string_view name() const override { return "CDVDFSV"; }
            [[nodiscard]] std::span<const uint32_t> sids() const override { return m_sids; }

            void reset() override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                closeHandlesLocked();
                m_files.clear();
                m_cache.clear();
                m_nextPseudoLbn = kPseudoLbnStart;
                m_streamLbn = 0u;
                m_transferErrors = 0u;
                m_searchFailLogs = 0u;
                m_readFailLogs = 0u;
                m_searchOkLogs = 0u;
                m_searchRawLogs = 0u;
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                RpcResult response{};
                response.handled = true;
                response.resultAddress = request.receive.address;

                std::lock_guard<std::mutex> lock(m_mutex);
                switch (request.sid)
                {
                case kCdInitSid:
                    handleInit(request);
                    break;
                case kCdScmdSid:
                    handleScmd(request);
                    break;
                case kCdNcmdSid:
                    handleNcmd(request);
                    break;
                case kCdPoffSid:
                    writeWords(request.receive, {1u});
                    break;
                case kCdSearchFileSid:
                    handleSearchFile(request);
                    break;
                case kCdDiskReadySid:
                case kCdDiskReady2Sid:
                    writeWords(request.receive, {static_cast<uint32_t>(kCdvdComplete)});
                    break;
                default:
                    response.handled = false;
                    break;
                }
                return response;
            }

            void appendDebugMetrics(std::vector<DebugMetric> &metrics) const override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                metrics.push_back({"files", m_files.size(), false});
                metrics.push_back({"next_pseudo_lbn", m_nextPseudoLbn, true});
                metrics.push_back({"transfer_errors", m_transferErrors, false});
            }

        private:
            struct FileEntry
            {
                std::string hostPath;
                uint64_t size = 0u;
                uint32_t baseLbn = 0u;
                uint32_t sectors = 0u;
                uint64_t handle = 0u;
            };

            void handleInit(const RpcRequest &request)
            {
                if (!m_loggedRoot)
                {
                    m_loggedRoot = true;
                    m_host.log(LogLevel::Info,
                               "[CDVDFSV] init cdRoot='" +
                                   sanitizePath(m_host.hostPath(HostPathKind::CdRoot)) + "'");
                }
                writeWords(request.receive, {1u, 0x0223u, 0x0223u, 0u});
            }

            void handleSearchFile(const RpcRequest &request)
            {
                std::vector<uint8_t> send;
                if (!readSend(request.send, send) || send.empty())
                {
                    writeWords(request.receive, {0u});
                    return;
                }

                // Packet layouts (see libcdvd-rpc.h):
                //   300 bytes: sceCdlFILE, attributes, path[256], eedest, layer
                //   296 bytes: sceCdlFILE, attributes, path[256], eedest
                //   292 bytes: sceCdlFILE, path[256], eedest
                size_t nameOffset = 36u;
                size_t destOffset = 292u;
                if (send.size() == 292u)
                {
                    nameOffset = 32u;
                    destOffset = 288u;
                }
                else if (send.size() < 296u)
                {
                    nameOffset = 32u;
                    destOffset = 0u;
                }

                const auto isPathLike = [](const std::string &value)
                {
                    if (value.size() < 3u)
                    {
                        return false;
                    }
                    for (const unsigned char ch : value)
                    {
                        if (ch < 0x20u || ch == 0x7Fu)
                        {
                            return false;
                        }
                    }
                    return value.find('\\') != std::string::npos ||
                           value.find('/') != std::string::npos ||
                           value.find('.') != std::string::npos;
                };

                if (!isPathLike(guestCString(send, nameOffset, 256u)))
                {
                    for (const size_t candidate : {0u, 32u, 36u})
                    {
                        if (candidate + 2u >= send.size())
                        {
                            continue;
                        }
                        if (isPathLike(guestCString(send, candidate, 256u)))
                        {
                            nameOffset = candidate;
                            destOffset = candidate == 36u ? 292u : candidate + 256u;
                            break;
                        }
                    }
                }
                if (destOffset + 4u > send.size())
                {
                    destOffset = 0u;
                }

                if (m_searchRawLogs < 64u)
                {
                    ++m_searchRawLogs;
                    logInfoFormat("[CDVDFSV] searchfile-raw size=%zu nameOffset=%zu name='%s'",
                                  send.size(), nameOffset,
                                  sanitizePath(guestCString(send, nameOffset, 256u)).c_str());
                }

                {
                    static uint32_t s_packetDumps = 0u;
                    if (s_packetDumps < 24u)
                    {
                        ++s_packetDumps;
                        char text[40 * 3 + 1] = {};
                        size_t used = 0u;
                        const size_t dumpSize = std::min<size_t>(40u, send.size());
                        for (size_t i = 0; i < dumpSize; ++i)
                        {
                            used += static_cast<size_t>(
                                std::snprintf(text + used, sizeof(text) - used, "%02x", send[i]));
                        }
                        const uint32_t dest = destOffset != 0u && destOffset + 4u <= send.size()
                                                  ? readLe32(send.data() + destOffset)
                                                  : 0u;
                        logInfoFormat("[CDVDFSV] searchfile-packet dest=0x%08x near=%s", dest, text);
                    }
                }

                std::string rawName = guestCString(send, nameOffset, 256u);
                if (rawName.empty())
                {
                    writeWords(request.receive, {0u});
                    return;
                }

                FileEntry entry{};
                if (!resolveFile(rawName, entry))
                {
                    logThrottled(m_searchFailLogs, "[CDVDFSV] searchfile failed path='%s'",
                                 sanitizePath(rawName).c_str());
                    writeWords(request.receive, {0u});
                    return;
                }

                std::array<uint8_t, 32> packed{};
                writeLe32(packed.data(), entry.baseLbn);
                writeLe32(packed.data() + 4, static_cast<uint32_t>(entry.size));

                if (m_searchOkLogs < 64u)
                {
                    ++m_searchOkLogs;
                    m_host.log(LogLevel::Info,
                               "[CDVDFSV] searchfile '" + sanitizePath(rawName) + "' -> '" +
                                   sanitizePath(entry.hostPath) + "' lbn=" +
                                   std::to_string(entry.baseLbn) + " size=" + std::to_string(entry.size));
                }

                std::string leaf = rawName;
                const size_t separator = leaf.find_last_of("\\/");
                if (separator != std::string::npos)
                {
                    leaf.erase(0u, separator + 1u);
                }
                const size_t semicolon = leaf.rfind(';');
                if (semicolon != std::string::npos)
                {
                    leaf.erase(semicolon);
                }
                std::strncpy(reinterpret_cast<char *>(packed.data() + 8), leaf.c_str(), 15);

                const std::tm now = readHostClock();
                packed[24] = 0u;
                packed[25] = toBcd(static_cast<uint32_t>(now.tm_sec));
                packed[26] = toBcd(static_cast<uint32_t>(now.tm_min));
                packed[27] = toBcd(static_cast<uint32_t>(now.tm_hour));
                packed[28] = toBcd(static_cast<uint32_t>(now.tm_mday));
                packed[29] = toBcd(static_cast<uint32_t>(now.tm_mon + 1));
                packed[30] = toBcd(static_cast<uint32_t>((now.tm_year + 1900) % 100));
                packed[31] = toBcd(static_cast<uint32_t>((now.tm_year + 1900) / 100));

                // The real server stores sceCdlFILE at the top of the request
                // packet and then DMAs it to the caller-provided EE address.
                m_host.writeGuest(request.send.address, packed.data(), packed.size());
                uint32_t dest = destOffset != 0u ? readLe32(send.data() + destOffset) : 0u;
                if (plausibleGuestAddress(dest) && dest != request.send.address)
                {
                    m_host.writeGuest(dest, packed.data(), packed.size());
                }

                writeWords(request.receive, {1u});
            }

            void handleNcmd(const RpcRequest &request)
            {
                std::vector<uint8_t> send;
                readSend(request.send, send);

                switch (static_cast<NCmd>(request.function))
                {
                case NCmd::Read:
                case NCmd::CddaRead:
                case NCmd::DvdRead:
                    readCommand(send);
                    break;
                case NCmd::GetToc:
                {
                    if (send.size() >= 4u)
                    {
                        const uint32_t tocAddress = readLe32(send.data());
                        if (plausibleGuestAddress(tocAddress))
                        {
                            std::vector<uint8_t> zeros(2064u, 0u);
                            m_host.writeGuest(tocAddress, zeros.data(), zeros.size());
                        }
                    }
                    writeWords(request.receive, {1u, 0u});
                    break;
                }
                case NCmd::Seek:
                    if (send.size() >= 4u)
                    {
                        m_streamLbn = readLe32(send.data());
                    }
                    break;
                case NCmd::Standby:
                case NCmd::Stop:
                case NCmd::Pause:
                case NCmd::ReadKey:
                    writeWords(request.receive, {1u, 0u, 0u, 0u});
                    break;
                case NCmd::Stream:
                    handleStream(send, request.receive);
                    break;
                case NCmd::CddaStream:
                    writeWords(request.receive, {0u});
                    break;
                case NCmd::NCmd:
                    writeWords(request.receive, {1u, 0u, 0u, 0u});
                    break;
                case NCmd::ReadIopMem:
                    writeWords(request.receive, {0u});
                    break;
                case NCmd::DiskReady:
                    writeWords(request.receive, {static_cast<uint32_t>(kCdvdComplete)});
                    break;
                case NCmd::ReadChain:
                    handleReadChain(send, request.receive);
                    break;
                default:
                    writeWords(request.receive, {0u});
                    break;
                }
            }

            void handleScmd(const RpcRequest &request)
            {
                switch (static_cast<SCmd>(request.function))
                {
                case SCmd::ReadClock:
                {
                    const std::tm now = readHostClock();
                    const std::array<uint8_t, 8> clock = {
                        0u,
                        toBcd(static_cast<uint32_t>(now.tm_sec)),
                        toBcd(static_cast<uint32_t>(now.tm_min)),
                        toBcd(static_cast<uint32_t>(now.tm_hour)),
                        0u,
                        toBcd(static_cast<uint32_t>(now.tm_mday)),
                        toBcd(static_cast<uint32_t>(now.tm_mon + 1)),
                        toBcd(static_cast<uint32_t>((now.tm_year + 1900) % 100)),
                    };
                    std::array<uint8_t, 16> reply{};
                    writeLe32(reply.data(), 1u);
                    std::memcpy(reply.data() + 4, clock.data(), clock.size());
                    const size_t replyBytes =
                        std::min<size_t>(reply.size(), request.receive.size);
                    if (request.receive.address != 0u && replyBytes != 0u)
                    {
                        m_host.writeGuest(request.receive.address, reply.data(), replyBytes);
                    }
                    break;
                }
                case SCmd::WriteClock:
                    writeWords(request.receive, {1u, 0u, 0u, 0u});
                    break;
                case SCmd::GetDiskType:
                    writeWords(request.receive, {static_cast<uint32_t>(kCdvdTypePs2Dvd)});
                    break;
                case SCmd::GetError:
                    writeWords(request.receive, {0u});
                    break;
                case SCmd::TrayReq:
                    writeWords(request.receive, {1u, 0u});
                    break;
                case SCmd::Status:
                    writeWords(request.receive, {static_cast<uint32_t>(kCdvdStatusRead)});
                    break;
                case SCmd::Break:
                case SCmd::CancelPowerOff:
                case SCmd::BlueLedCtrl:
                case SCmd::PowerOff:
                case SCmd::MMode:
                case SCmd::SetThreadPriority:
                case SCmd::CtrlAdOut:
                case SCmd::AutoAdjustCtrl:
                case SCmd::ForbidDvdp:
                case SCmd::ForbidRead:
                case SCmd::SpinCtrl:
                case SCmd::BootCertify:
                case SCmd::Apply:
                    writeWords(request.receive, {1u, 0u, 0u, 0u});
                    break;
                default:
                    writeWords(request.receive, {1u, 0u, 0u, 0u});
                    break;
                }
            }

            void handleStream(const std::vector<uint8_t> &send, GuestBuffer receive)
            {
                if (send.size() < 20u)
                {
                    writeWords(receive, {0u});
                    return;
                }

                const uint32_t lbn = readLe32(send.data());
                const uint32_t sectors = readLe32(send.data() + 4);
                const uint32_t buffer = readLe32(send.data() + 8);
                const auto command = static_cast<StreamCommand>(readLe32(send.data() + 12));

                uint32_t result = 0u;
                switch (command)
                {
                case StreamCommand::Start:
                case StreamCommand::Seek:
                case StreamCommand::SeekF:
                    m_streamLbn = lbn;
                    result = 1u;
                    break;
                case StreamCommand::Read:
                    result = readSectors(m_streamLbn, sectors, buffer);
                    m_streamLbn += result;
                    break;
                case StreamCommand::Stop:
                case StreamCommand::Init:
                case StreamCommand::Pause:
                case StreamCommand::Resume:
                    result = 1u;
                    break;
                case StreamCommand::Stat:
                default:
                    result = 0u;
                    break;
                }
                writeWords(receive, {result});
            }

            void handleReadChain(const std::vector<uint8_t> &send, GuestBuffer receive)
            {
                bool ok = true;
                for (size_t offset = 0u; offset + 12u <= send.size() && offset < 64u * 12u; offset += 12u)
                {
                    const uint32_t lbn = readLe32(send.data() + offset);
                    const uint32_t sectors = readLe32(send.data() + offset + 4);
                    const uint32_t buffer = readLe32(send.data() + offset + 8);
                    if (lbn == 0xFFFFFFFFu || sectors == 0xFFFFFFFFu || buffer == 0xFFFFFFFFu)
                    {
                        break;
                    }
                    if (readSectors(lbn, sectors, buffer) != sectors)
                    {
                        ok = false;
                        break;
                    }
                }
                writeWords(receive, {ok ? 1u : 0u});
            }

            void readCommand(const std::vector<uint8_t> &send)
            {
                if (send.size() < 20u)
                {
                    return;
                }
                const uint32_t lbn = readLe32(send.data());
                const uint32_t sectors = readLe32(send.data() + 4);
                const uint32_t buffer = readLe32(send.data() + 8);
                const uint32_t intrData = readLe32(send.data() + 16);
                const uint32_t readPos = send.size() >= 24u ? readLe32(send.data() + 20) : 0u;

                // Unaligned read layout consumed by libcdvd's _CdAlignReadBuffer.
                if (plausibleGuestAddress(intrData))
                {
                    const std::array<uint8_t, 16> zeros{};
                    m_host.writeGuest(intrData, zeros.data(), zeros.size());
                }

                if (sectors == 0u || buffer == 0u)
                {
                    if (plausibleGuestAddress(readPos))
                    {
                        const uint32_t zero = 0u;
                        m_host.writeGuest(readPos, &zero, sizeof(zero));
                    }
                    return;
                }
                const uint32_t copied = readSectors(lbn, sectors, buffer);
                if (plausibleGuestAddress(readPos))
                {
                    const uint32_t bytes = copied * kCdSectorSize;
                    m_host.writeGuest(readPos, &bytes, sizeof(bytes));
                }
            }

            uint32_t readSectors(uint32_t lbn, uint32_t sectors, uint32_t guestAddress)
            {
                if (sectors == 0u)
                {
                    return 0u;
                }
                if (!plausibleGuestAddress(guestAddress))
                {
                    ++m_transferErrors;
                    logThrottled(m_readFailLogs, "[CDVDFSV] read lbn=0x%08x sectors=%u bad guest buffer 0x%08x",
                                 lbn, sectors, guestAddress);
                    return 0u;
                }

                auto it = m_files.upper_bound(lbn);
                if (it == m_files.begin())
                {
                    logThrottled(m_readFailLogs, "[CDVDFSV] read lbn=0x%08x sectors=%u not mapped",
                                 lbn, sectors);
                    return 0u;
                }
                --it;
                FileEntry &entry = it->second;
                if (lbn >= entry.baseLbn + entry.sectors)
                {
                    logThrottled(m_readFailLogs, "[CDVDFSV] read lbn=0x%08x sectors=%u outside file",
                                 lbn, sectors);
                    return 0u;
                }

                if (entry.handle == 0u)
                {
                    entry.handle = m_host.openHostFile(entry.hostPath);
                    if (entry.handle == 0u)
                    {
                        ++m_transferErrors;
                        logThrottled(m_readFailLogs, "[CDVDFSV] cannot open '%s'",
                                     sanitizePath(entry.hostPath).c_str());
                        return 0u;
                    }
                }

                const uint64_t sectorOffset = static_cast<uint64_t>(lbn - entry.baseLbn);
                uint64_t byteOffset = sectorOffset * kCdSectorSize;
                uint64_t remaining = static_cast<uint64_t>(sectors) * kCdSectorSize;
                std::vector<uint8_t> chunk(static_cast<size_t>(std::min<uint64_t>(remaining, kMaxTransferBytes)));
                uint32_t copied = 0u;

                while (remaining > 0u)
                {
                    const size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, chunk.size()));
                    std::memset(chunk.data(), 0, want);

                    size_t readBytes = 0u;
                    if (byteOffset < entry.size)
                    {
                        const size_t available = static_cast<size_t>(
                            std::min<uint64_t>(want, entry.size - byteOffset));
                        if (!m_host.readHostFile(entry.handle, byteOffset, chunk.data(), available, readBytes))
                        {
                            readBytes = 0u;
                        }
                    }

                    if (!m_host.writeGuest(guestAddress, chunk.data(), want))
                    {
                        ++m_transferErrors;
                        return copied;
                    }

                    byteOffset += want;
                    remaining -= want;
                    guestAddress += static_cast<uint32_t>(want);
                    copied += static_cast<uint32_t>(want / kCdSectorSize);
                }

                return copied;
            }

            bool resolveFile(const std::string &rawPath, FileEntry &entryOut)
            {
                std::string path = rawPath;
                const size_t colon = path.find(':');
                if (colon != std::string::npos && colon < 12u)
                {
                    path.erase(0u, colon + 1u);
                }
                std::string key = path;
                std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch)
                               { return static_cast<char>(std::tolower(ch)); });

                if (key.rfind("\\str\\", 0u) == 0u &&
                    std::filesystem::exists("skip_str.flag"))
                {
                    static bool s_loggedSkip = false;
                    if (!s_loggedSkip)
                    {
                        s_loggedSkip = true;
                        logInfoFormat("[CDVDFSV] EXPERIMENT: refusing STR stream '%s'", key.c_str());
                    }
                    return false;
                }

                auto cached = m_cache.find(key);
                if (cached != m_cache.end())
                {
                    entryOut = cached->second;
                    auto existing = m_files.find(entryOut.baseLbn);
                    if (existing != m_files.end())
                    {
                        existing->second = entryOut;
                    }
                    else
                    {
                        m_files.emplace(entryOut.baseLbn, entryOut);
                    }
                    return true;
                }

                const std::string hostPath = m_host.translateGuestPath(path);
                if (hostPath.empty())
                {
                    logThrottled(m_searchFailLogs, "[CDVDFSV] no host mapping for '%s'",
                                 sanitizePath(rawPath).c_str());
                    return false;
                }

                const uint64_t handle = m_host.openHostFile(hostPath);
                if (handle == 0u)
                {
                    logThrottled(m_searchFailLogs, "[CDVDFSV] cannot open host file '%s'",
                                 sanitizePath(hostPath).c_str());
                    return false;
                }

                uint64_t size = 0u;
                if (!m_host.hostFileSize(handle, size))
                {
                    m_host.closeHostFile(handle);
                    return false;
                }

                entryOut.hostPath = hostPath;
                entryOut.size = size;
                entryOut.sectors = static_cast<uint32_t>((size + kCdSectorSize - 1u) / kCdSectorSize);
                if (entryOut.sectors == 0u)
                {
                    entryOut.sectors = 1u;
                }
                entryOut.handle = handle;

                const uint32_t publishedLbn = m_host.registerCdFile(hostPath, size);
                if (publishedLbn != 0u)
                {
                    entryOut.baseLbn = publishedLbn;
                }
                else
                {
                    entryOut.baseLbn = m_nextPseudoLbn;
                    m_nextPseudoLbn += entryOut.sectors + 1u;
                }

                m_cache.emplace(key, entryOut);
                m_files.insert_or_assign(entryOut.baseLbn, entryOut);
                return true;
            }

            bool readSend(GuestBuffer send, std::vector<uint8_t> &out)
            {
                out.assign(send.size, 0u);
                if (send.address == 0u || send.size == 0u)
                {
                    return false;
                }
                return m_host.readGuest(send.address, out.data(), out.size());
            }

            void writeWords(GuestBuffer receive, std::initializer_list<uint32_t> words)
            {
                if (receive.address == 0u || receive.size == 0u)
                {
                    return;
                }
                std::array<uint32_t, 8> buffer{};
                size_t count = 0u;
                for (uint32_t value : words)
                {
                    if (count >= buffer.size())
                    {
                        break;
                    }
                    buffer[count++] = value;
                }
                (void)writeRpcWords(m_host, receive, std::span<const uint32_t>(buffer.data(), count));
            }

            void logInfoFormat(const char *format, ...)
            {
                char message[512] = {};
                va_list arguments;
                va_start(arguments, format);
                std::vsnprintf(message, sizeof(message), format, arguments);
                va_end(arguments);
                m_host.log(LogLevel::Info, message);
            }

            void logThrottled(uint32_t &counter, const char *format, ...)
            {
                constexpr uint32_t kMaxLogsPerCategory = 24u;
                if (counter >= kMaxLogsPerCategory)
                {
                    return;
                }
                ++counter;

                char message[512] = {};
                va_list arguments;
                va_start(arguments, format);
                std::vsnprintf(message, sizeof(message), format, arguments);
                va_end(arguments);
                m_host.log(LogLevel::Warning, message);
            }

            void closeHandlesLocked()
            {
                for (auto &[base, entry] : m_files)
                {
                    if (entry.handle != 0u)
                    {
                        m_host.closeHostFile(entry.handle);
                        entry.handle = 0u;
                    }
                }
            }

            IopHost &m_host;
            mutable std::mutex m_mutex;
            std::array<uint32_t, 7> m_sids = {
                kCdInitSid,
                kCdScmdSid,
                kCdNcmdSid,
                kCdPoffSid,
                kCdSearchFileSid,
                kCdDiskReadySid,
                kCdDiskReady2Sid,
            };
            std::map<uint32_t, FileEntry> m_files;
            std::map<std::string, FileEntry> m_cache;
            uint32_t m_nextPseudoLbn = kPseudoLbnStart;
            uint32_t m_streamLbn = 0u;
            uint32_t m_transferErrors = 0u;
            uint32_t m_searchFailLogs = 0u;
            uint32_t m_readFailLogs = 0u;
            uint32_t m_searchOkLogs = 0u;
            uint32_t m_searchRawLogs = 0u;
            bool m_loggedRoot = false;
        };
    }

    std::unique_ptr<IopService> createCdvdfsvService(IopHost &host)
    {
        return std::make_unique<CdvdfsvService>(host);
    }
}
