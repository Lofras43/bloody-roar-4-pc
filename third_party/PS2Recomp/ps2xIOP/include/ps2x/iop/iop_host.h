#pragma once

#include "ps2x/iop/iop_types.h"

#include <functional>
#include <vector>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ps2x::iop
{
    enum class HostPathKind : uint32_t
    {
        ElfDirectory = 0,
        CdRoot = 1,
        CdImage = 2,
        HostRoot = 3,
        MemoryCardRoot = 4,
    };

    enum class LogLevel : uint32_t
    {
        Debug = 0,
        Info = 1,
        Warning = 2,
        Error = 3,
    };

    enum class MemoryCardOperation : uint32_t
    {
        Init,
        GetInfo,
        Open,
        Close,
        Seek,
        Read,
        Write,
        Flush,
        Chdir,
        GetDir,
        SetFileInfo,
        Delete,
        Format,
        Unformat,
        Mkdir,
    };

    struct MemoryCardRequest
    {
        MemoryCardOperation operation = MemoryCardOperation::Init;
        // The fifth argument is carried in $t0 by the EE n32 ABI
        std::array<uint32_t, 5> arguments{};
    };

    class IopHost
    {
    public:
        virtual ~IopHost() = default;

        virtual bool readGuest(uint32_t address, void *destination, size_t size) const = 0;
        virtual bool writeGuest(uint32_t address, const void *source, size_t size) = 0;
        virtual bool zeroGuest(uint32_t address, size_t size) = 0;
        virtual bool normalizeGuestAddress(uint32_t address, uint32_t &normalized) const = 0;

        // IOP RAM is a distinct address space from the EE guest. TODO remove this later
        virtual bool readIopMemory(uint32_t address, void *destination, size_t size) const
        {
            (void)address;
            (void)destination;
            (void)size;
            return false;
        }
        virtual bool writeIopMemory(uint32_t address, const void *source, size_t size)
        {
            (void)address;
            (void)source;
            (void)size;
            return false;
        }
        virtual bool zeroIopMemory(uint32_t address, size_t size)
        {
            (void)address;
            (void)size;
            return false;
        }
        virtual bool normalizeIopAddress(uint32_t address, uint32_t &normalized) const
        {
            (void)address;
            normalized = 0u;
            return false;
        }
        virtual uint32_t allocateIopHandle(IopHandleKind kind) = 0;
        virtual uint32_t allocateGuest(uint32_t size, uint32_t alignment) = 0;
        virtual void freeGuest(uint32_t address) = 0;

        virtual void audioCommand(uint32_t sid, uint32_t function, GuestBuffer send, GuestBuffer receive) = 0;

        // Mixed SPU2 output: interleaved stereo 16-bit frames at 48 kHz, produced in emulated time.
        virtual void audioOutput(const int16_t *samples, size_t frames)
        {
            (void)samples;
            (void)frames;
        }

        virtual std::string hostPath(HostPathKind kind) const = 0;
        virtual std::string translateGuestPath(std::string_view path) const = 0;
        virtual uint64_t openHostFile(std::string_view path) = 0;
        virtual bool hostFileSize(uint64_t handle, uint64_t &size) const = 0;
        virtual bool readHostFile(uint64_t handle,
                                  uint64_t offset,
                                  void *destination,
                                  size_t size,
                                  size_t &bytesRead) = 0;
        virtual void closeHostFile(uint64_t handle) = 0;

        // Publish a resolved CD file so EE-side sceCd* stubs can serve reads
        // for the pseudo-LBN returned by the CDVDFSV SearchFile service.
        // Returns 0 when the host does not expose a shared CD registry.
        virtual uint32_t registerCdFile(std::string_view hostPath, uint64_t sizeBytes)
        {
            (void)hostPath;
            (void)sizeBytes;
            return 0u;
        }

        // The file published through registerCdFile that holds a sector. IOP modules read the sectors the EE
        // gave them, so both sides must agree on the numbering. Returns false when no file holds it.
        virtual bool findCdFile(uint32_t lbn, std::string &hostPath, uint32_t &baseLbn, uint64_t &sizeBytes) const
        {
            (void)lbn;
            (void)hostPath;
            (void)baseLbn;
            (void)sizeBytes;
            return false;
        }

        virtual int32_t memoryCard(const MemoryCardRequest &request) = 0;

        virtual bool hasGuestFunction(uint32_t address) const = 0;
        virtual bool invokeGuestFunction(uint64_t callToken,
                                         uint32_t address,
                                         uint32_t a0,
                                         uint32_t a1,
                                         uint32_t a2,
                                         uint32_t a3,
                                         uint32_t *resultAddress) = 0;

        // Deliver an IOP -> EE SIF command packet. The default keeps hosts
        // which do not emulate the EE command dispatcher source-compatible.
        virtual bool sendSifCommand(uint32_t commandId,
                                    const void *packet,
                                    size_t packetSize)
        {
            (void)commandId;
            (void)packet;
            (void)packetSize;
            return false;
        }

        // IOP -> EE RPC. The EE guest owns the RPC servers, so the host is the
        // only component that can tell whether a sid is served (function
        // pointer != 0) and which guest-side handle to expose to the IOP.
        virtual bool eeRpcServerHandle(uint32_t sid, uint32_t &serverHandle) const
        {
            (void)sid;
            (void)serverHandle;
            return false;
        }

        // Runs an EE RPC server asynchronously and hands its reply back when it returns.
        virtual bool callEeRpc(uint32_t serverHandle,
                               uint32_t function,
                               const std::vector<uint8_t> &payload,
                               uint32_t replySize,
                               std::function<void(const std::vector<uint8_t> &)> onReply)
        {
            (void)serverHandle;
            (void)function;
            (void)payload;
            (void)replySize;
            (void)onReply;
            return false;
        }

        virtual void log(LogLevel level, std::string_view message) = 0;
    };
}
