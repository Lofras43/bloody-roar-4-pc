#include "GameModule.h"
#include "Words.h"
#include "launcher_internal.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>

namespace launcher
{
    namespace fs = std::filesystem;

    namespace
    {
        // The program is this very executable translated: another edition of the game would not run.
        constexpr uint64_t kBootSize = 3093100u;
        constexpr uint64_t kBootHash = 0x1c7492daf0638126ull;

        uint64_t hash(uint64_t h, const uint8_t *data, size_t size)
        {
            for (size_t i = 0; i < size; ++i)
                h = (h ^ data[i]) * 1099511628211ull;
            return h;
        }
        constexpr uint64_t kHashStart = 1469598103934665603ull;

        uint32_t le32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) | (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
        }

        // An ISO 9660 image, or a raw one with 2352 bytes per sector.
        class Disc
        {
        public:
            struct File
            {
                std::string path;
                uint32_t sector = 0;
                uint64_t size = 0;
            };
            bool open(const fs::path &path)
            {
                m_file.open(path, std::ios::binary);
                if (!m_file)
                    return false;
                std::vector<uint8_t> volume(2048);
                const struct { uint32_t sector, header; } layouts[] = {{2048u, 0u}, {2352u, 24u}, {2352u, 16u}};
                for (const auto &layout : layouts)
                {
                    m_sector = layout.sector;
                    m_header = layout.header;
                    if (read(16u, volume.data(), 2048u) && volume[0] == 1u && std::memcmp(volume.data() + 1, "CD001", 5) == 0)
                    {
                        std::memcpy(m_root, volume.data() + 156, sizeof(m_root));
                        return true;
                    }
                }
                return false;
            }
            bool list(std::vector<File> &out)
            {
                return folder(le32(m_root + 2), le32(m_root + 10), "", 0, out);
            }
            // Whole sectors from `sector` on, `size` bytes of them.
            bool read(uint32_t sector, uint8_t *data, size_t size)
            {
                m_file.clear();
                if (m_sector == 2048u)
                {
                    m_file.seekg(static_cast<std::streamoff>(sector) * 2048);
                    m_file.read(reinterpret_cast<char *>(data), static_cast<std::streamsize>(size));
                    return static_cast<size_t>(m_file.gcount()) == size;
                }
                while (size != 0u)
                {
                    const size_t part = std::min<size_t>(size, 2048u);
                    m_file.seekg(static_cast<std::streamoff>(sector++) * m_sector + m_header);
                    m_file.read(reinterpret_cast<char *>(data), static_cast<std::streamsize>(part));
                    if (static_cast<size_t>(m_file.gcount()) != part)
                        return false;
                    data += part;
                    size -= part;
                }
                return true;
            }

        private:
            bool folder(uint32_t sector, uint32_t size, const std::string &prefix, int depth, std::vector<File> &out)
            {
                if (depth > 8 || size > (16u << 20u))
                    return false;
                std::vector<uint8_t> data((static_cast<size_t>(size) + 2047u) & ~size_t{2047u});
                if (!read(sector, data.data(), data.size()))
                    return false;
                for (size_t at = 0; at + 33u < data.size();)
                {
                    const uint8_t length = data[at];
                    if (length == 0u)
                    {
                        at = (at / 2048u + 1u) * 2048u;
                        continue;
                    }
                    const uint8_t *entry = data.data() + at;
                    const uint8_t nameLength = entry[32];
                    if (at + length > data.size() || 33u + nameLength > length)
                        return false;
                    at += length;
                    std::string name(reinterpret_cast<const char *>(entry + 33), nameLength);
                    if (nameLength == 1u && static_cast<uint8_t>(name[0]) <= 1u)
                        continue;
                    name = name.substr(0, name.find(';'));
                    // Names come from the image: nothing in them may lead elsewhere.
                    if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos)
                        return false;
                    if (entry[25] & 2u)
                    {
                        if (!folder(le32(entry + 2), le32(entry + 10), prefix + name + "/", depth + 1, out))
                            return false;
                    }
                    else
                        out.push_back({prefix + name, le32(entry + 2), le32(entry + 10)});
                }
                return true;
            }
            std::ifstream m_file;
            uint32_t m_sector = 2048, m_header = 0;
            uint8_t m_root[34] = {};
        };
    }

    bool installed(const fs::path &game)
    {
        std::error_code e;
        return copied(game) && (!GameModule::separate() || fs::file_size(GameModule::file(game), e) > 0u && !e);
    }

    bool copied(const fs::path &game)
    {
        std::error_code e;
        return fs::file_size(game / kBootFile, e) == kBootSize && !e && fs::is_directory(game / "FPACK", e) && fs::is_directory(game / "MODULES", e) && fs::is_directory(game / "STR", e);
    }

    std::vector<fs::path> findDiscImages(const fs::path &root)
    {
        std::vector<fs::path> found;
        const std::function<void(const fs::path &, int)> look = [&](const fs::path &folder, int depth)
        {
            std::error_code e;
            for (fs::directory_iterator it(folder, fs::directory_options::skip_permission_denied, e), end; !e && it != end; it.increment(e))
            {
                std::error_code ignored;
                if (it->is_directory(ignored))
                {
                    if (depth > 0)
                        look(it->path(), depth - 1);
                    continue;
                }
                std::string extension = utf8(it->path().extension());
                std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if ((extension == ".iso" || extension == ".bin") && it->file_size(ignored) > (100u << 20u))
                    found.push_back(it->path());
            }
        };
        look(root, 0);
        look(root / "disc", 2);
        // Whichever is the game goes first.
        std::stable_partition(found.begin(), found.end(), [](const fs::path &path)
                              {
            Disc disc;
            std::vector<Disc::File> files;
            return disc.open(path) && disc.list(files) && std::any_of(files.begin(), files.end(), [](const Disc::File &f) { return f.path == kBootFile; }); });
        return found;
    }

    Installer::~Installer()
    {
        m_cancel = true;
        if (m_thread.joinable())
            m_thread.join();
    }

    std::string Installer::error()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_error;
    }

    void Installer::start(const fs::path &image, const fs::path &game, const fs::path &kit)
    {
        if (m_running)
            return;
        if (m_thread.joinable())
            m_thread.join();
        m_done = m_total = 0u;
        m_cancel = m_finished = m_preparing = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_error.clear();
        }
        m_running = true;
        m_thread = std::thread([this, image, game, kit]()
                               {
            try
            {
                if ((image.empty() || copy(image, game)) && GameModule::separate())
                    prepare(game, kit);
            }
            catch (const std::exception &e)
            {
                fail(Words::tr("No se pudo instalar: ") + e.what());
            }
            m_finished = true;
            m_running = false; });
    }

    void Installer::fail(const std::string &why)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_error = why;
    }

    namespace
    {
        int64_t now()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
    }

    int Installer::minutesLeft() const
    {
        const double done = progress(), spent = static_cast<double>(now() - m_began) / 60000.0;
        if (!m_preparing || done < 0.08 || spent < 0.4)
            return 0;
        return static_cast<int>(spent / done * (1.0 - done)) + 1;
    }

    // Translates and compiles the copied game (ps2xPrepare), which takes minutes and every core there is.
    void Installer::prepare(const fs::path &game, const fs::path &kit)
    {
        m_done = 0u;
        m_total = 1000u;
        m_began = now();
        m_preparing = true;
        const fs::path module = GameModule::file(game);
        std::error_code e;
        const fs::space_info space = fs::space(game, e);
        if (!e && space.available < (1200ull << 20u))
            return fail("No hay espacio suficiente en el disco duro para preparar el juego: hace falta cerca de 1 GB.");
#if defined(_WIN32)
        const fs::path program = kit / "preparar.exe";
#else
        const fs::path program = kit / "preparar";
#endif
        std::string why;
        const int code = runQuietly(program, {game / kBootFile, kit, module}, [&](const std::string &line)
                                    {
            if (line.rfind("P ", 0) == 0)
                m_done = static_cast<uint64_t>(std::clamp(std::atoi(line.c_str() + 2), 0, 1000));
            else if (line.rfind("E ", 0) == 0)
                why = line.substr(2); }, [this]()
                                    { return !m_cancel; });
        fs::path work = module;
        work += ".trabajo";
        if (code != 0)
        {
            if (m_cancel)
                fs::remove_all(work, e); // otherwise what happened is written in there
            return fail(m_cancel ? "Instalación cancelada." : Words::tr("No se pudo preparar el juego. Si tu antivirus ha bloqueado algo de la carpeta \"compilar\", permítelo y vuelve a intentarlo.") + " (" + (why.empty() ? std::to_string(code) : why.substr(0, 160)) + ")");
        }
        // Those of other versions are of no use now.
        for (fs::directory_iterator it(game, e), end; !e && it != end; it.increment(e))
        {
            const std::string name = utf8(it->path().filename());
            std::error_code ignored;
            if (name.rfind("programa-", 0) == 0 && it->path() != module)
                fs::remove_all(it->path(), ignored);
        }
    }

    bool Installer::copy(const fs::path &image, const fs::path &game)
    {
        const auto fail = [this](const char *why)
        {
            this->fail(why);
            return false;
        };
        Disc disc;
        if (!disc.open(image))
            return fail("Ese archivo no es una imagen de disco que pueda leer.");
        std::vector<Disc::File> files;
        if (!disc.list(files))
            return fail("La imagen del disco está incompleta o dañada.");
        // Padding that fills the disc; the game never opens it.
        std::erase_if(files, [](const Disc::File &f) { return f.path.rfind("DUMMY/", 0) == 0; });
        const auto boot = std::find_if(files.begin(), files.end(), [](const Disc::File &f) { return f.path == kBootFile; });
        if (boot == files.end())
            return fail("Este disco no es Bloody Roar 4 de Estados Unidos (SLUS-20795).");
        std::vector<uint8_t> buffer(static_cast<size_t>(boot->size));
        if (boot->size != kBootSize || !disc.read(boot->sector, buffer.data(), buffer.size()) || hash(kHashStart, buffer.data(), buffer.size()) != kBootHash)
            return fail("Es Bloody Roar 4, pero el archivo principal no coincide con el original.");

        uint64_t total = 0;
        for (const Disc::File &f : files)
            total += f.size;
        m_total = total;
        std::error_code e;
        fs::create_directories(game, e);
        const fs::space_info space = fs::space(game, e);
        if (!e && space.available < total + (64u << 20u))
            return fail("No hay espacio suficiente en el disco duro: hace falta cerca de 1 GB.");

        // The file that marks the game as installed goes last.
        std::swap(*boot, files.back());
        buffer.resize(4u << 20u);
        for (const Disc::File &f : files)
        {
            const fs::path target = game / fs::path(f.path);
            const fs::path partial = target.parent_path() / (target.filename().string() + ".part");
            fs::create_directories(target.parent_path(), e);
            {
                std::ofstream out(partial, std::ios::binary | std::ios::trunc);
                uint32_t sector = f.sector;
                for (uint64_t left = f.size; left != 0u;)
                {
                    if (m_cancel)
                    {
                        out.close();
                        fs::remove(partial, e);
                        return fail("Instalación cancelada.");
                    }
                    const size_t part = static_cast<size_t>(std::min<uint64_t>(left, buffer.size()));
                    if (!disc.read(sector, buffer.data(), part))
                        return fail("La imagen del disco está incompleta o dañada.");
                    out.write(reinterpret_cast<const char *>(buffer.data()), static_cast<std::streamsize>(part));
                    sector += static_cast<uint32_t>(part / 2048u);
                    left -= part;
                    m_done += part;
                }
                out.close();
                if (!out)
                    return fail("No se pudo escribir en la carpeta del juego.");
            }
            fs::rename(partial, target, e);
            if (e)
                return fail("No se pudo escribir en la carpeta del juego.");
        }
        fs::create_directories(game / "mc0", e);
        fs::create_directories(game / "mc1", e);
        return true;
    }
}
