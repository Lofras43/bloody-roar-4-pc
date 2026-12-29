#include "Controls.h"
#include "Replay.h"
#include "Words.h"
#include "updates.h"
#include "launcher.h"
#include "GameModule.h"
#include "launcher_internal.h"

#include "NetSession.h"

#include "raylib.h"
#include "raymath.h"
#include "rlgl.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>

// Of the library under raylib: what a key writes with the keyboard there is.
extern "C" const char *glfwGetKeyName(int key, int scancode);

namespace
{
    using Words::tr;
    using namespace launcher;
    namespace fs = std::filesystem;

    // Drawn on a canvas 960 units high, whatever the window.
    constexpr float kHeight = 960.0f, kWidth = 1280.0f;
    constexpr Color kNight{13, 9, 11, 255}, kBone{240, 230, 216, 255}, kDim{151, 135, 130, 255}, kFaint{92, 78, 78, 255},
        kBlood{178, 20, 32, 255}, kDeep{74, 8, 18, 255}, kAmber{255, 176, 72, 255};

    struct Settings
    {
        bool gpu = true;
        int scale = 3;
        bool fullScreen = false;
        int brightness = 4, filter = 1;
        bool counter = true;
        bool music = true;
        bool everybody = true; // all the fighters can be chosen
        bool sharp = true;     // enlarged textures
        bool wide = true;      // the fights in 16:9
        bool smooth = true;    // edges
        bool replays = true;   // sessions are kept
        bool english = !Words::systemSpeaksSpanish();
        Controls::Set controls;
        std::string friendAddress;
        std::string name = "Jugador";
        int avatar = 0; // kAvatarCount is their own picture

        void load(const fs::path &file)
        {
            std::ifstream in(file);
            for (std::string line; std::getline(in, line);)
            {
                const size_t at = line.find('=');
                if (at == std::string::npos)
                    continue;
                const std::string name = line.substr(0, at);
                if (name == "direccion_amigo")
                    friendAddress = line.substr(at + 1, 40);
                if (name == "nombre" && line.size() > at + 1)
                    this->name = line.substr(at + 1, 40);
                if (name == "avatar")
                {
                    const std::string which = line.substr(at + 1);
                    for (int i = 0; i < kAvatarCount; ++i)
                        if (which == kAvatars[i].name)
                            avatar = i;
                    if (which == "propio")
                        avatar = kAvatarCount;
                }
                const char *const list = line.c_str() + at + 1;
                if (name == "teclas_jugador1")
                    Controls::read(list, controls.keys[0]);
                else if (name == "teclas_jugador2")
                    Controls::read(list, controls.keys[1]);
                else if (name == "mando_jugador1")
                    Controls::read(list, controls.buttons[0]);
                else if (name == "mando_jugador2")
                    Controls::read(list, controls.buttons[1]);
                else if (name == "idioma")
                    english = line.substr(at + 1, 2) == "en";
                const int value = std::atoi(line.c_str() + at + 1);
                if (name == "tarjeta_grafica")
                    gpu = value != 0;
                else if (name == "resolucion")
                    scale = std::clamp(value, 1, 4);
                else if (name == "pantalla_completa")
                    fullScreen = value != 0;
                else if (name == "brillo")
                    brightness = std::clamp(value, 0, 10);
                else if (name == "filtro")
                    filter = std::clamp(value, 0, 2);
                else if (name == "musica_menu")
                    music = value != 0;
                else if (name == "texturas_hd")
                    sharp = value != 0;
                else if (name == "pantalla_ancha")
                    wide = value != 0;
                else if (name == "bordes_suaves")
                    smooth = value != 0;
                else if (name == "repeticiones")
                    replays = value != 0;
                else if (name == "todos_los_personajes")
                    everybody = value != 0;
                else if (name == "contador_fps")
                    counter = value != 0;
            }
        }
        void save(const fs::path &file) const
        {
            std::ofstream(file, std::ios::trunc) << "tarjeta_grafica=" << (gpu ? 1 : 0) << "\nresolucion=" << scale << "\npantalla_completa=" << (fullScreen ? 1 : 0) << "\nbrillo=" << brightness << "\nfiltro=" << filter
                                                   << "\ncontador_fps=" << (counter ? 1 : 0)
                                                   << "\nmusica_menu=" << (music ? 1 : 0) << "\ntexturas_hd=" << (sharp ? 1 : 0) << "\npantalla_ancha=" << (wide ? 1 : 0) << "\nbordes_suaves=" << (smooth ? 1 : 0) << "\nrepeticiones=" << (replays ? 1 : 0)
                                                   << "\nidioma=" << (english ? "en" : "es") << "\nteclas_jugador1=" << Controls::text(controls.keys[0]) << "\nteclas_jugador2=" << Controls::text(controls.keys[1])
                                                   << "\nmando_jugador1=" << Controls::text(controls.buttons[0]) << "\nmando_jugador2=" << Controls::text(controls.buttons[1])
                                                   << "\ntodos_los_personajes=" << (everybody ? 1 : 0) << "\ndireccion_amigo=" << friendAddress
                                                   << "\nnombre=" << name << "\navatar=" << (avatar < kAvatarCount ? kAvatars[avatar].name : "propio") << "\n";
        }
    };

    struct Input
    {
        bool up = false, down = false, left = false, right = false, accept = false, back = false, click = false, moved = false;
        Vector2 mouse{};
    };

    float ease(float t)
    {
        t = std::clamp(t, 0.0f, 1.0f);
        return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
    }
    Color mix(Color a, Color b, float t)
    {
        t = std::clamp(t, 0.0f, 1.0f);
        auto channel = [t](unsigned char x, unsigned char y) { return static_cast<unsigned char>(static_cast<float>(x) + (static_cast<float>(y) - static_cast<float>(x)) * t); };
        return {channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), channel(a.a, b.a)};
    }

    class Menu
    {
    public:
        explicit Menu(fs::path root) : m_root(std::move(root))
        {
            m_settings.load(m_root / "ajustes.ini");
            NetSession::setUnlocked(m_settings.everybody);
            NetSession::setWide(m_settings.wide);
            Words::setEnglish(m_settings.english);
            m_marker = m_root / "logs" / "arrancando";
            std::error_code e;
            if (fs::exists(m_marker, e))
            {
                // The last start with the graphics card never got going.
                fs::remove(m_marker, e);
                if (m_settings.gpu)
                {
                    m_settings.gpu = false;
                    m_settings.scale = std::min(m_settings.scale, 2);
                    m_notice = "La última vez el juego se cerró al arrancar con la tarjeta gráfica. He puesto el modo por procesador; puedes cambiarlo en Ajustes.";
                }
            }
            m_ready = installed(game());
            if (!m_ready)
            {
                m_images = findDiscImages(m_root);
                m_item = kInstall;
                m_inPanel = true;
            }
        }

        bool run()
        {
            SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_VSYNC_HINT);
            InitWindow(960, 720, "Bloody Roar 4");
            const int monitor = GetMonitorHeight(GetCurrentMonitor());
            if (monitor > 0)
            {
                const int height = std::clamp(monitor * 4 / 5, 480, 960);
                SetWindowSize(height * 4 / 3, height);
                SetWindowPosition((GetMonitorWidth(GetCurrentMonitor()) - height * 4 / 3) / 2, (monitor - height) / 2);
            }
            SetWindowMinSize(640, 480);
            SetExitKey(KEY_NULL);
            SetTargetFPS(75);
#if !defined(_WIN32) // there it comes with the program
            setIcon();
#endif
            // Gamepads the program does not know by itself, in the format of SDL's list.
            if (std::ifstream known(m_root / "gamecontrollerdb.txt"); known)
                SetGamepadMappings(std::string((std::istreambuf_iterator<char>(known)), std::istreambuf_iterator<char>()).c_str());
            Updates::look();
            startMusic();
            loadPortraits();
            bool play = false, leave = false;
            while (!leave && !play)
            {
                playMusic();
                if (WindowShouldClose())
                    leave = true;
                m_time += std::min(GetFrameTime(), 0.05f);
                refreshFonts();
                const Input in = read();
                // Drawn at twice the size and shrunk, for smooth edges. A window with multisampling would not do: the
                // game shares its textures with it, and drivers want both to have the same format.
                BeginTextureMode(m_canvas);
                ClearBackground(kNight);
                rlDisableBackfaceCulling();
                backdrop();
                update(in, play, leave);
                rlDrawRenderBatchActive();
                rlEnableBackfaceCulling();
                EndTextureMode();
                BeginDrawing();
                rlDisableColorBlend();
                DrawTexturePro(m_canvas.texture, {0.0f, 0.0f, width(), -height()}, {0.0f, 0.0f, static_cast<float>(GetScreenWidth()), static_cast<float>(GetScreenHeight())}, {}, 0.0f, WHITE);
                rlDrawRenderBatchActive();
                rlEnableColorBlend();
                EndDrawing();
            }
            m_settings.save(m_root / "ajustes.ini");
            stopMusic();
            for (auto &font : m_fonts)
                UnloadFont(font.second);
            m_fonts.clear();
            for (Texture2D &portrait : m_portraits)
                UnloadTexture(portrait);
            forgetGuests();
            for (Texture2D &frame : m_film)
                UnloadTexture(frame);
            UnloadRenderTexture(m_canvas);
            if (!play)
            {
                NetSession::cancel();
                CloseWindow();
                return false;
            }
            NetSession::setPlayer({m_settings.name, {}});
            if (NetSession::wide() && !m_settings.fullScreen && !IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE) && std::abs(GetScreenWidth() * 3 - GetScreenHeight() * 4) < GetScreenHeight())
            {
                // Room for a wide picture, if the monitor has it.
                const int monitor = GetCurrentMonitor(), high = GetScreenHeight(), wide = std::min(high * 16 / 9, GetMonitorWidth(monitor) * 19 / 20);
                const Vector2 corner = GetWindowPosition();
                SetWindowSize(wide, high);
                SetWindowPosition(static_cast<int>(GetMonitorPosition(monitor).x) + (GetMonitorWidth(monitor) - wide) / 2, static_cast<int>(corner.y));
            }
            BeginDrawing();
            ClearBackground(BLACK);
            EndDrawing();
            return true;
        }

        const Settings &settings() const { return m_settings; }
        const fs::path &marker() const { return m_marker; }
        bool online() const { return m_online; }
        bool watching() const { return m_watching; }

    private:
        enum Item
        {
            kPlay,
            kVideo,
            kControls,
            kProfile,
            kOnline,
            kReplays,
            kInstall,
            kLeave,
            kItems
        };

        fs::path game() const { return m_root / "game"; }

        // ---- Text --------------------------------------------------------------------------------------

        enum Face
        {
            kDisplay,
            kLabel,
            kText
        };
        // Glyphs are made at the size they are shown, so they stay sharp in any window.
        const Font &font(Face face, float size)
        {
            const int pixels = std::max(8, static_cast<int>(std::lround(size * 1.2f * m_scale)));
            Font &f = m_fonts[{static_cast<int>(face), pixels}];
            if (f.texture.id == 0)
            {
                static std::vector<int> letters;
                if (letters.empty())
                {
                    for (int c = 32; c < 127; ++c)
                        letters.push_back(c);
                    for (int c = 0xA1; c <= 0xFF; ++c)
                        letters.push_back(c);
                    for (int c : {0x2013, 0x2014, 0x2026, 0x2022, 0x2039, 0x203A})
                        letters.push_back(c);
                }
                const unsigned char *data = face == kDisplay ? kDisplayFont : face == kLabel ? kLabelFont : kTextFont;
                const int bytes = face == kDisplay ? kDisplayFontSize : face == kLabel ? kLabelFontSize : kTextFontSize;
                f = LoadFontFromMemory(".ttf", data, bytes, pixels, letters.data(), static_cast<int>(letters.size()));
                SetTextureFilter(f.texture, TEXTURE_FILTER_BILINEAR);
            }
            return f;
        }
        float width() const { return static_cast<float>(m_canvas.texture.width); }
        float height() const { return static_cast<float>(m_canvas.texture.height); }
        void refreshFonts()
        {
            const int wide = std::max(GetScreenWidth(), 1) * 2, high = std::max(GetScreenHeight(), 1) * 2;
            if (m_canvas.id == 0 || m_canvas.texture.width != wide || m_canvas.texture.height != high)
            {
                if (m_canvas.id != 0)
                    UnloadRenderTexture(m_canvas);
                m_canvas = LoadRenderTexture(wide, high);
                SetTextureFilter(m_canvas.texture, TEXTURE_FILTER_BILINEAR);
            }
            const float scale = std::min(height() / kHeight, width() / kWidth);
            if (scale != m_scale)
            {
                for (auto &f : m_fonts)
                    UnloadFont(f.second);
                m_fonts.clear();
            }
            m_scale = scale;
            m_offset = {(width() - kWidth * scale) * 0.5f, (height() - kHeight * scale) * 0.5f};
        }
        Vector2 at(float x, float y) const { return {m_offset.x + x * m_scale, m_offset.y + y * m_scale}; }
        float measure(Face face, float size, const std::string &words, float spacing = 0.0f)
        {
            const std::string text = tr(words);
            const Font &f = font(face, size);
            return MeasureTextEx(f, text.c_str(), static_cast<float>(f.baseSize), (spacing + (face == kDisplay ? 0.0f : 0.7f)) * m_scale).x / m_scale;
        }
        void write(Face face, float size, float x, float y, const std::string &words, Color color, float spacing = 0.0f)
        {
            const std::string text = tr(words);
            const Font &f = font(face, size);
            Vector2 p = at(x, y);
            p.x = std::round(p.x), p.y = std::round(p.y);
            DrawTextEx(f, text.c_str(), p, static_cast<float>(f.baseSize), (spacing + (face == kDisplay ? 0.0f : 0.7f)) * m_scale, color);
        }
        // Wrapped to a width; returns where the next line would go.
        float paragraph(float size, float x, float y, float width, const std::string &words, Color color)
        {
            const std::string text = tr(words);
            std::string line;
            size_t start = 0;
            while (start < text.size())
            {
                size_t end = text.find(' ', start);
                if (end == std::string::npos)
                    end = text.size();
                const std::string word = text.substr(start, end - start);
                const std::string longer = line.empty() ? word : line + " " + word;
                if (!line.empty() && measure(kText, size, longer) > width)
                {
                    write(kText, size, x, y, line, color);
                    y += size * 1.36f;
                    line = word;
                }
                else
                    line = longer;
                start = end + 1;
            }
            write(kText, size, x, y, line, color);
            return y + size * 1.36f;
        }

        // ---- Shapes ------------------------------------------------------------------------------------

        void quad(Vector2 a, Vector2 b, Vector2 c, Vector2 d, Color ca, Color cb, Color cc, Color cd)
        {
            rlSetTexture(GetShapesTexture().id);
            const Rectangle r = GetShapesTextureRectangle();
            const float u = (r.x + r.width * 0.5f) / static_cast<float>(GetShapesTexture().width), v = (r.y + r.height * 0.5f) / static_cast<float>(GetShapesTexture().height);
            rlBegin(RL_QUADS);
            const Vector2 p[4] = {a, b, c, d};
            const Color q[4] = {ca, cb, cc, cd};
            for (int i = 0; i < 4; ++i)
            {
                rlColor4ub(q[i].r, q[i].g, q[i].b, q[i].a);
                rlTexCoord2f(u, v);
                rlVertex2f(p[i].x, p[i].y);
            }
            rlEnd();
            rlSetTexture(0);
        }
        // A bar whose ends lean like a cut.
        void slab(float x, float y, float width, float height, Color left, Color right)
        {
            const float lean = height * 0.28f;
            quad(at(x, y), at(x - lean, y + height), at(x + width - lean, y + height), at(x + width, y), left, left, right, right);
        }

        // The backdrop is a short film shown at half its speed: each picture melts into the next.
        void film(float w, float h)
        {
            const Media reel = backdropFrames();
            auto number = [&](size_t i) { uint32_t v = 0; std::memcpy(&v, reel.data + i * 4u, 4u); return v; };
            if (m_frames.empty())
            {
                size_t at = (static_cast<size_t>(number(0)) + 1u) * 4u;
                for (uint32_t i = 0; i < number(0); ++i)
                {
                    m_frames.push_back({reel.data + at, number(i + 1u)});
                    at += number(i + 1u);
                }
            }
            const float place = m_time * 12.0f;
            const int count = static_cast<int>(m_frames.size()), first = static_cast<int>(place) % count;
            for (int i = 0; i < 2; ++i)
            {
                const int wanted = (first + i) % count;
                const size_t slot = static_cast<size_t>(wanted % 2);
                if (m_shownFrame[slot] == wanted)
                    continue;
                int fw = 0, fh = 0;
                const Media &frame = m_frames[static_cast<size_t>(wanted)];
                std::vector<uint8_t> rgb = decodeFrame(frame.data, frame.size, fw, fh);
                if (rgb.empty())
                    return;
                if (m_film[slot].id == 0)
                {
                    m_film[slot] = LoadTextureFromImage(Image{rgb.data(), fw, fh, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8});
                    SetTextureFilter(m_film[slot], TEXTURE_FILTER_BILINEAR);
                    SetTextureWrap(m_film[slot], TEXTURE_WRAP_CLAMP);
                }
                else
                    UpdateTexture(m_film[slot], rgb.data());
                m_shownFrame[slot] = wanted;
            }
            // Fills the window; what does not fit is lost on the left, where there is only dark.
            const Texture2D &a = m_film[static_cast<size_t>(first % 2)], &b = m_film[static_cast<size_t>((first + 1) % count % 2)];
            const float fw = static_cast<float>(a.width), fh = static_cast<float>(a.height);
            const float wide = std::min(fw, fh * w / h), high = std::min(fh, wide * h / w);
            const Rectangle from{fw - wide, (fh - high) * 0.5f, wide, high};
            const float light = ease(m_time / 1.2f), t = place - std::floor(place);
            DrawTexturePro(a, from, {0.0f, 0.0f, w, h}, {}, 0.0f, Fade(WHITE, light));
            DrawTexturePro(b, from, {0.0f, 0.0f, w, h}, {}, 0.0f, Fade(WHITE, light * t));
        }

        void backdrop()
        {
            const float w = width(), h = height();
            film(w, h);
            // Keeps the words on the left readable.
            DrawRectangleGradientH(0, 0, static_cast<int>(w) + 1, static_cast<int>(h), Fade(kNight, 0.95f), Fade(kNight, m_dim));
            for (int i = 0; i < 46; ++i)
            {
                const float seed = static_cast<float>(i) * 12.9898f;
                auto random = [seed](float k) { const float v = std::sin(seed * k) * 43758.547f; return v - std::floor(v); };
                const float life = std::fmod(m_time * (0.05f + 0.07f * random(1.3f)) + random(2.7f), 1.0f);
                const float x = w * (0.42f + 0.60f * random(3.1f)) + std::sin(m_time * (0.6f + random(4.4f)) + seed) * h * 0.018f;
                const float y = h * (1.04f - 1.10f * life);
                DrawCircleV({x, y}, h * (0.0010f + 0.0020f * random(5.9f)), Fade(mix(kAmber, kBlood, life), std::sin(PI * life) * 0.75f));
            }
        }

        // ---- Music -------------------------------------------------------------------------------------

        struct Tune
        {
            Music music{};
            float volume = 0.0f;
        };
        void startMusic()
        {
            InitAudioDevice();
            if (!IsAudioDeviceReady())
                return;
            // Enough ahead for the menu to stop for a moment.
            SetAudioStreamBufferSizeDefault(16384);
            const Media tunes[2] = {menuMusic(), roomMusic()};
            for (size_t i = 0; i < 2u; ++i)
            {
                m_tunes[i].music = LoadMusicStreamFromMemory(".ogg", tunes[i].data, static_cast<int>(tunes[i].size));
                m_tunes[i].music.looping = true;
            }
            SetAudioStreamBufferSizeDefault(0);
        }
        // One for the menu, another for the room: they give way to each other.
        void playMusic()
        {
            if (!m_typing && IsKeyPressed(KEY_M))
                m_settings.music = !m_settings.music;
            for (size_t i = 0; i < 2u; ++i)
            {
                Tune &tune = m_tunes[i];
                if (!IsMusicValid(tune.music))
                    continue;
                const float target = m_settings.music && (i == 1u) == m_connecting ? 0.65f : 0.0f;
                tune.volume += std::clamp(target - tune.volume, -GetFrameTime() * 0.9f, GetFrameTime() * 0.7f);
                if (target > 0.0f && !IsMusicStreamPlaying(tune.music))
                    PlayMusicStream(tune.music);
                if (target == 0.0f && tune.volume <= 0.0f)
                {
                    if (IsMusicStreamPlaying(tune.music))
                        PauseMusicStream(tune.music);
                    continue;
                }
                SetMusicVolume(tune.music, tune.volume);
                UpdateMusicStream(tune.music);
            }
        }
        // Fades out and leaves the sound card to the game.
        void stopMusic()
        {
            for (int i = 0; i < 28; ++i)
            {
                bool any = false;
                for (Tune &tune : m_tunes)
                    if (IsMusicValid(tune.music) && tune.volume > 0.0f)
                    {
                        tune.volume = std::max(0.0f, tune.volume - 0.025f);
                        SetMusicVolume(tune.music, tune.volume);
                        UpdateMusicStream(tune.music);
                        any = true;
                    }
                if (!any)
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
            }
            for (Tune &tune : m_tunes)
            {
                if (IsMusicValid(tune.music))
                    UnloadMusicStream(tune.music);
                tune = {};
            }
            if (IsAudioDeviceReady())
                CloseAudioDevice();
        }

        void setIcon()
        {
            Image icon = GenImageColor(64, 64, kNight);
            for (int mark = 0; mark < 3; ++mark)
                for (int y = 6; y < 58; ++y)
                {
                    const float t = static_cast<float>(y - 6) / 52.0f;
                    const float x = 30.0f + static_cast<float>(mark) * 13.0f - t * 18.0f, half = 4.2f * std::sin(PI * std::min(t * 0.92f + 0.08f, 1.0f));
                    for (int px = static_cast<int>(x - half); px <= static_cast<int>(x + half); ++px)
                        ImageDrawPixel(&icon, px, y, mix(kBlood, kAmber, t * 0.5f));
                }
            SetWindowIcon(icon);
            UnloadImage(icon);
        }

        // ---- Input -------------------------------------------------------------------------------------

        Input read()
        {
            Input in;
            auto key = [](int k) { return IsKeyPressed(k) || IsKeyPressedRepeat(k); };
            // Letters are text while an address is typed.
            const bool letters = !m_typing;
            in.up = key(KEY_UP) || (letters && key(KEY_W));
            in.down = key(KEY_DOWN) || (letters && key(KEY_S));
            in.left = key(KEY_LEFT) || (letters && key(KEY_A));
            in.right = key(KEY_RIGHT) || (letters && key(KEY_D));
            in.accept = IsKeyPressed(KEY_ENTER) || (letters && (IsKeyPressed(KEY_SPACE) || IsKeyPressed(KEY_X))) || IsKeyPressed(KEY_KP_ENTER);
            // The key that is being chosen does nothing else.
            if (m_waiting)
                return waitingInput();
            in.back = IsKeyPressed(KEY_ESCAPE) || (letters && (IsKeyPressed(KEY_BACKSPACE) || IsKeyPressed(KEY_C)));
            for (int pad = 0; pad < 2; ++pad)
            {
                if (!IsGamepadAvailable(pad))
                    continue;
                in.up |= IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_LEFT_FACE_UP);
                in.down |= IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_LEFT_FACE_DOWN);
                in.left |= IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_LEFT_FACE_LEFT);
                in.right |= IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
                in.accept |= IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN) || IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_MIDDLE_RIGHT);
                in.back |= IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT);
            }
            const Vector2 mouse = GetMousePosition(), moved = GetMouseDelta();
            in.mouse = {(mouse.x * 2.0f - m_offset.x) / m_scale, (mouse.y * 2.0f - m_offset.y) / m_scale};
            in.moved = moved.x != 0.0f || moved.y != 0.0f;
            in.click = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
            if (IsKeyPressed(KEY_F11))
                ToggleBorderlessWindowed();
            return in;
        }
        static bool over(const Input &in, float x, float y, float w, float h)
        {
            return in.mouse.x >= x && in.mouse.x < x + w && in.mouse.y >= y && in.mouse.y < y + h;
        }

        // ---- Pages -------------------------------------------------------------------------------------

        void update(const Input &in, bool &play, bool &leave)
        {
            const float shown = ease((m_time - 0.25f) / 0.4f);
            const Color title = Fade(kBone, shown);
            write(kDisplay, 156.0f, 88.0f, 52.0f, "BLOODY ROAR 4", title, 1.0f);
            write(kText, 25.0f, 95.0f, 236.0f, "Port nativo para PC, creado por", Fade(kDim, shown));
            write(kLabel, 27.0f, 95.0f + measure(kText, 25.0f, "Port nativo para PC, creado por") + 9.0f, 233.0f, "L53", Fade(kAmber, shown));

            // The menu gives way to an installation until it is done.
            const bool busy = m_installer.running() || m_connecting;
            m_typing = false;
            static const char *const names[kItems] = {"Jugar", "Ajustes", "Controles", "Perfil", "En línea", "Repeticiones", "Instalar", "Salir"};
            const float top = 330.0f, step = 67.0f;
            if (!busy)
            {
                for (int i = 0; i < kItems; ++i)
                    if (over(in, 70.0f, top + step * static_cast<float>(i), 380.0f, step))
                    {
                        if (in.moved || in.click)
                        {
                            if (m_item != i)
                                m_row = 0;
                            m_item = i;
                            m_inPanel = false;
                        }
                        if (in.click)
                            choose(play, leave);
                    }
                if (!m_inPanel)
                {
                    const int before = m_item;
                    if (in.up)
                        m_item = (m_item + kItems - 1) % kItems;
                    if (in.down)
                        m_item = (m_item + 1) % kItems;
                    if (m_item != before)
                        m_row = 0;
                    if (in.accept || (in.right && (m_item == kVideo || m_item == kControls || m_item == kReplays || m_item == kProfile || m_item == kInstall || m_item == kOnline)))
                    {
                        choose(play, leave);
                        m_fresh = true;
                    }
                }
                else if (!m_waiting && (in.back || (in.left && (m_item == kInstall || m_item == kOnline || m_item == kReplays))))
                    m_inPanel = false;
            }
            m_slab += (static_cast<float>(m_item) - m_slab) * std::min(1.0f, GetFrameTime() * 18.0f);
            if (std::fabs(m_slab - static_cast<float>(m_item)) < 0.002f)
                m_slab = static_cast<float>(m_item);
            slab(94.0f, top + 4.0f + step * m_slab, 330.0f * shown, step - 10.0f, m_inPanel ? mix(kBlood, kDeep, 0.65f) : kBlood, m_inPanel ? Fade(kDeep, 0.2f) : mix(kBlood, kDeep, 0.6f));
            for (int i = 0; i < kItems; ++i)
            {
                const float near = 1.0f - std::min(1.0f, std::fabs(m_slab - static_cast<float>(i)));
                const bool off = (i == kPlay && !m_ready) || busy;
                write(kDisplay, 54.0f, 112.0f + 10.0f * near, top - 4.0f + step * static_cast<float>(i), names[i], Fade(mix(off ? kFaint : kDim, off ? kDim : kBone, near), shown), 0.5f);
            }

            const float target = m_item == kPlay || m_item == kLeave ? 0.0f : 0.80f;
            m_dim += (target - m_dim) * std::min(1.0f, GetFrameTime() * 7.0f);

            switch (m_item)
            {
            case kPlay:
                pagePlay();
                break;
            case kVideo:
                pageVideo(in);
                break;
            case kControls:
                pageControls(in);
                break;
            case kProfile:
                pageProfile(in);
                break;
            case kOnline:
                pageOnline(in, play);
                break;
            case kReplays:
                pageReplays(in, play);
                break;
            case kInstall:
                pageInstall(in);
                break;
            default:
                break;
            }
            m_fresh = false;
            const char *hint = m_waiting ? "Esc: dejarlo como estaba" : m_inPanel && m_item == kVideo ? "Arriba / abajo: opción     Izquierda / derecha: cambiar     Esc: volver" : "Flechas o mando: elegir     Enter o X: aceptar     F11: pantalla completa";
            write(kText, 21.0f, 94.0f, 893.0f, hint, Fade(kFaint, shown));
            const std::string version = tr("Versión ") + NetSession::version();
            if (const std::string newer = Updates::newer(); !newer.empty())
            {
                const std::string text = tr("Hay una versión nueva: ") + newer + tr(". Pulsa N para descargarla.");
                write(kLabel, 25.0f, kPanelX + kPanelW - measure(kLabel, 25.0f, text), 60.0f, text, kAmber);
                if (!m_typing && !m_waiting && IsKeyPressed(KEY_N))
                    OpenURL(Updates::page().c_str());
            }
            write(kText, 21.0f, kPanelX + kPanelW - measure(kText, 21.0f, version), 893.0f, version, Fade(kFaint, shown));
        }

        void choose(bool &play, bool &leave)
        {
            switch (m_item)
            {
            case kPlay:
                if (m_ready)
                    play = true;
                else
                {
                    m_item = kInstall;
                    m_inPanel = true;
                }
                break;
            case kVideo:
            case kControls:
            case kReplays:
            case kInstall:
            case kProfile:
            case kOnline:
                m_inPanel = true;
                break;
            case kLeave:
                leave = true;
                break;
            default:
                break;
            }
        }

        static constexpr float kPanelX = 560.0f, kPanelW = 630.0f, kPanelY = 338.0f;

        void heading(const std::string &text)
        {
            write(kDisplay, 62.0f, kPanelX, kPanelY - 2.0f, text, kBone, 0.5f);
        }

        static std::string resolution(int scale)
        {
            return std::to_string(640 * scale) + " × " + std::to_string(448 * scale);
        }

        void pagePlay()
        {
            if (!m_notice.empty())
                paragraph(25.0f, kPanelX, 700.0f, kPanelW, m_notice, kAmber);
            std::string line = !m_ready ? "Primero instala el juego desde tu disco." : tr(m_settings.gpu ? "Tarjeta gráfica" : "Procesador") + ", " + resolution(m_settings.scale) + tr(m_settings.fullScreen ? ", pantalla completa" : ", en ventana");
            const float width = measure(kText, 25.0f, line);
            write(kText, 25.0f, kPanelX + kPanelW - width, 843.0f, line, m_ready ? kDim : kAmber);
        }

        static constexpr int kRows = 12;
        void pageVideo(const Input &in)
        {
            heading("Ajustes");
            struct Row
            {
                const char *name;
                std::string value;
                std::string help;
                std::function<void(int)> change;
            };
            Settings &s = m_settings;
            static const char *const sizes[4] = {"La original de la PS2.", "El doble que la original.", "El triple: se ve nítida en un monitor 1080p.", "La máxima. Para monitores grandes y tarjetas con fuerza."};
            static const char *const filters[3] = {"Original", "Vivo", "TV antigua"};
            static const char *const filterHelp[3] = {"La imagen tal como la dibuja el juego.", "Bordes más definidos, brillo en las luces y más color.", "Líneas y suavidad de un televisor de los de antes."};
            const Row rows[kRows] = {
                {"Dibujar con", s.gpu ? "Tarjeta gráfica" : "Procesador",
                 s.gpu ? "Lo más fluido en casi todos los PC. Necesita OpenGL 3.3; si la tarjeta no puede, el juego usa el procesador." : "No usa la tarjeta gráfica. Necesita un procesador de muchos núcleos.",
                 [&](int) { s.gpu = !s.gpu; }},
                {"Resolución", resolution(s.scale), tr(sizes[s.scale - 1]) + tr(" También con F2 mientras juegas."), [&](int by) { s.scale = std::clamp(s.scale + by, 1, 4); }},
                {"Pantalla", s.fullScreen ? "Completa" : "Ventana", "También con F11 mientras juegas.", [&](int) { s.fullScreen = !s.fullScreen; }},
                {"Formato", s.wide ? "Ancho 16:9" : "Original 4:3", s.wide ? "Se ve más escenario a los lados en las peleas. En una sala vale el de quien la creó." : "Como en la PS2. En una sala vale el de quien la creó.",
                 [&](int) { s.wide = !s.wide; NetSession::setWide(s.wide); }},
                {"Brillo", std::to_string(s.brightness) + tr(" de 10"), "Aclara las zonas oscuras. 0 es la imagen original. También con F3.", [&](int by) { s.brightness = std::clamp(s.brightness + by, 0, 10); }},
                {"Filtro", filters[s.filter], tr(filterHelp[s.filter]) + tr(" También con F4."), [&](int by) { s.filter = (s.filter + by + 3) % 3; }},
                {"Bordes suaves", s.smooth ? "Sí" : "No", "Quita los dientes de sierra. También con F7.", [&](int) { s.smooth = !s.smooth; }},
                {"Texturas HD", s.sharp ? "Sí" : "No", "Texturas y letras a 4x con IA. La primera vez mejoran mientras juegas. También con F6.", [&](int) { s.sharp = !s.sharp; }},
                {"Contador de FPS", s.counter ? "Sí" : "No", "También con F5 mientras juegas.", [&](int) { s.counter = !s.counter; }},
                {"Música del menú", s.music ? "Sí" : "No", "También puedes apagarla con la tecla M en este menú.", [&](int) { s.music = !s.music; }},
                {"Guardar repeticiones", s.replays ? "Sí" : "No", "Guarda las últimas 20 sesiones para volver a verlas. Ocupan muy poco.", [&](int) { s.replays = !s.replays; }},
                {"Idioma", s.english ? "English" : "Español", "El de este menú y los avisos. El juego está en inglés.", [&](int) { s.english = !s.english; Words::setEnglish(s.english); }},
            };
            const float top = kPanelY + 66.0f, step = 34.0f;
            for (int i = 0; i < kRows; ++i)
                if (over(in, kPanelX - 16.0f, top + step * static_cast<float>(i), kPanelW + 32.0f, step) && (in.moved || in.click))
                {
                    m_row = i;
                    m_inPanel = true;
                }
            int by = 0;
            if (m_inPanel && !m_fresh)
            {
                if (in.up)
                    m_row = (m_row + kRows - 1) % kRows;
                if (in.down)
                    m_row = (m_row + 1) % kRows;
                by = in.right || in.accept ? 1 : in.left ? -1 : 0;
                const float y = top + step * static_cast<float>(m_row);
                if (in.click && over(in, kPanelX + 250.0f, y, 70.0f, step))
                    by = -1;
                else if (in.click && over(in, kPanelX + 320.0f, y, kPanelW - 304.0f, step))
                    by = 1;
                // The last resolution leads back to the first for those who only press one button.
                if (by == 1 && m_row == 1 && s.scale == 4 && !in.right)
                    s.scale = 1, by = 0;
                else if (by == 1 && m_row == 4 && s.brightness == 10 && !in.right)
                    s.brightness = 0, by = 0;
                if (by != 0)
                    rows[m_row].change(by);
            }
            for (int i = 0; i < kRows; ++i)
            {
                const float y = top + step * static_cast<float>(i);
                const bool active = m_inPanel && i == m_row;
                if (active)
                    slab(kPanelX - 10.0f, y + 2.0f, kPanelW + 20.0f, step - 3.0f, Fade(kBlood, 0.42f), Fade(kDeep, 0.35f));
                write(kText, 25.0f, kPanelX + 8.0f, y + 1.0f, rows[i].name, active ? kBone : kDim);
                const std::string value = by != 0 && i == m_row ? "" : rows[i].value;
                const float width = measure(kLabel, 27.0f, value), centre = kPanelX + 450.0f;
                write(kLabel, 27.0f, centre - width * 0.5f, y - 1.0f, value, active ? kAmber : kBone);
                const Color arrow = active ? kBone : kFaint;
                const float middle = y + step * 0.5f - 1.0f;
                const bool first = (i == 1 && s.scale == 1) || (i == 4 && s.brightness == 0), last = (i == 1 && s.scale == 4) || (i == 4 && s.brightness == 10);
                DrawTriangle(at(kPanelX + 284.0f, middle), at(kPanelX + 298.0f, middle + 8.0f), at(kPanelX + 298.0f, middle - 8.0f), first ? Fade(arrow, 0.2f) : arrow);
                DrawTriangle(at(kPanelX + 616.0f, middle), at(kPanelX + 602.0f, middle - 8.0f), at(kPanelX + 602.0f, middle + 8.0f), last ? Fade(arrow, 0.2f) : arrow);
            }
            paragraph(24.0f, kPanelX + 8.0f, top + step * static_cast<float>(kRows) + 8.0f, kPanelW - 20.0f, rows[m_row].help, kDim);
        }

        static std::string keyName(int key)
        {
            switch (key)
            {
            case KEY_UP: return tr("Flecha arriba");
            case KEY_DOWN: return tr("Flecha abajo");
            case KEY_LEFT: return tr("Flecha izq.");
            case KEY_RIGHT: return tr("Flecha der.");
            case KEY_SPACE: return tr("Espacio");
            case KEY_ENTER: return "Enter";
            case KEY_TAB: return "Tab";
            case KEY_BACKSPACE: return tr("Retroceso");
            case KEY_LEFT_SHIFT: return tr("Mayús izq.");
            case KEY_RIGHT_SHIFT: return tr("Mayús der.");
            case KEY_LEFT_CONTROL: return tr("Ctrl izq.");
            case KEY_RIGHT_CONTROL: return tr("Ctrl der.");
            case KEY_LEFT_ALT: return "Alt";
            case KEY_RIGHT_ALT: return "Alt Gr";
            case KEY_CAPS_LOCK: return tr("Bloq Mayús");
            case KEY_INSERT: return "Insert";
            case KEY_DELETE: return tr("Supr");
            case KEY_HOME: return tr("Inicio");
            case KEY_END: return tr("Fin");
            case KEY_PAGE_UP: return tr("Re Pág");
            case KEY_PAGE_DOWN: return tr("Av Pág");
            case KEY_KP_ENTER: return "Num Enter";
            case KEY_KP_DECIMAL: return "Num .";
            case KEY_KP_ADD: return "Num +";
            case KEY_KP_SUBTRACT: return "Num -";
            case KEY_KP_MULTIPLY: return "Num *";
            case KEY_KP_DIVIDE: return "Num /";
            default: break;
            }
            if (key >= KEY_KP_0 && key <= KEY_KP_9)
                return "Num " + std::to_string(key - KEY_KP_0);
            if (key > 32 && key < 97)
            {
                // What that key writes on this keyboard, if it says.
                const char *shown = glfwGetKeyName(key, 0);
                std::string name = shown && *shown ? shown : std::string(1, static_cast<char>(key));
                if (name.size() == 1u)
                    name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
                return name;
            }
            return tr("Tecla ") + std::to_string(key);
        }
        static std::string buttonName(int button)
        {
            static const char *const names[] = {"", "Cruceta arriba", "Cruceta derecha", "Cruceta abajo", "Cruceta izq.", "Y  (Triángulo)", "B  (Círculo)", "A  (X de PS)", "X  (Cuadrado)",
                                                "L1", "L2", "R1", "R2", "Select", "Guía", "Start", "L3", "R3"};
            return button > 0 && button < static_cast<int>(std::size(names)) ? tr(names[button]) : "?";
        }

        // Of all gamepads.
        static int buttonPressed(bool held = false)
        {
            for (int pad = 0; pad < 4; ++pad)
                if (IsGamepadAvailable(pad))
                    for (int button = GAMEPAD_BUTTON_LEFT_FACE_UP; button <= GAMEPAD_BUTTON_RIGHT_THUMB; ++button)
                        if (held ? IsGamepadButtonDown(pad, button) : IsGamepadButtonPressed(pad, button))
                            return button;
            return 0;
        }

        // Nothing for the menu while a key or button is being chosen; the choice is made here.
        Input waitingInput()
        {
            if (m_held)
            {
                m_held = false; // the press that asked for this one
                while (GetKeyPressed() != 0)
                {
                }
                return {};
            }
            Controls::Set &set = m_settings.controls;
            Controls::List &list = m_column == 0 ? set.keys[static_cast<size_t>(m_player)] : set.buttons[static_cast<size_t>(m_player)];
            const size_t action = static_cast<size_t>(m_row - 1);
            int chosen = m_column == 0 ? GetKeyPressed() : buttonPressed();
            if (IsKeyPressed(KEY_ESCAPE) || IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
            {
                m_waiting = false;
                return {};
            }
            if (chosen <= 0 || (m_column == 0 && ((chosen >= KEY_F1 && chosen <= KEY_F12) || chosen == KEY_LEFT_SUPER || chosen == KEY_RIGHT_SUPER)))
                return {};
            // Whatever had it takes the old one, so that nothing is left without.
            const int before = list[action];
            if (m_column == 0)
            {
                for (Controls::List &other : set.keys)
                    for (int &key : other)
                        if (key == chosen)
                            key = before;
            }
            else
                for (int &button : list)
                    if (button == chosen)
                        button = before;
            list[action] = chosen;
            m_waiting = false;
            return {};
        }

        void pageControls(const Input &in)
        {
            heading("Controles");
            constexpr int kLines = Controls::kActions + 2; // the player, the actions, back to the first ones
            static const char *const actions[Controls::kActions] = {"Arriba", "Abajo", "Izquierda", "Derecha", "X", "Círculo", "Cuadrado", "Triángulo", "L1", "R1", "L2", "R2", "Start", "Select"};
            const float left = kPanelX + 8.0f, first = kPanelX + 168.0f, second = kPanelX + 392.0f, top = kPanelY + 66.0f, step = 28.0f, size = 23.0f;
            Controls::Set &set = m_settings.controls;
            const float widths[2] = {214.0f, 236.0f}, starts[2] = {first, second};
            bool pick = false;
            if (m_inPanel && !m_waiting)
            {
                m_row = std::clamp(m_row, 0, kLines - 1);
                if (!m_fresh)
                {
                    if (in.up)
                        m_row = (m_row + kLines - 1) % kLines;
                    if (in.down)
                        m_row = (m_row + 1) % kLines;
                    if (m_row == 0 && (in.left || in.right || in.accept))
                        m_player = 1 - m_player;
                    else if (in.left || in.right)
                        m_column = 1 - m_column;
                    else if (in.accept)
                        pick = true;
                }
            }
            for (int i = 0; i < kLines && !m_waiting; ++i)
            {
                const float y = top + step * static_cast<float>(i);
                if (!over(in, kPanelX - 10.0f, y, kPanelW + 20.0f, step) || !(in.moved || in.click))
                    continue;
                m_row = i;
                if (i > 0 && i <= Controls::kActions)
                    m_column = in.mouse.x >= second - 8.0f ? 1 : 0;
                if (!in.click)
                    continue;
                m_inPanel = true;
                if (i == 0)
                    m_player = 1 - m_player;
                else
                    pick = i == kLines - 1 || in.mouse.x >= first - 8.0f;
            }
            if (pick && m_row == kLines - 1)
                set.keys = Controls::kKeys, set.buttons = {Controls::kButtons, Controls::kButtons};
            else if (pick && m_row > 0)
                m_waiting = m_held = true;

            for (int i = 0; i < kLines; ++i)
            {
                const float y = top + step * static_cast<float>(i);
                const bool here = m_inPanel && i == m_row;
                if (i == 0)
                {
                    if (here)
                        slab(kPanelX - 10.0f, y, kPanelW + 20.0f, step - 1.0f, Fade(kBlood, 0.42f), Fade(kDeep, 0.35f));
                    write(kLabel, 25.0f, left, y - 1.0f, tr("Jugador ") + std::to_string(m_player + 1) + "  ‹ ›", here ? kBone : kAmber);
                    write(kText, size, first, y + 1.0f, "Teclado", kDim);
                    write(kText, size, second, y + 1.0f, "Mando", kDim);
                    continue;
                }
                if (i == kLines - 1)
                {
                    if (here)
                        slab(kPanelX - 10.0f, y + 3.0f, 420.0f, step, Fade(kBlood, 0.42f), Fade(kDeep, 0.35f));
                    write(kText, size, left, y + 5.0f, "Volver a los de siempre", here ? kBone : kDim);
                    continue;
                }
                const size_t action = static_cast<size_t>(i - 1);
                write(kText, size, left, y + 1.0f, actions[action], here ? kBone : kDim);
                for (int column = 0; column < 2; ++column)
                {
                    const bool chosen = here && column == m_column;
                    if (chosen)
                        slab(starts[column] - 10.0f, y, widths[column], step - 1.0f, m_waiting ? kAmber : Fade(kBlood, 0.8f), m_waiting ? mix(kAmber, kDeep, 0.4f) : Fade(kDeep, 0.5f));
                    const std::string what = chosen && m_waiting ? tr(column == 0 ? "Pulsa una tecla…" : "Pulsa un botón…")
                                             : column == 0       ? keyName(set.keys[static_cast<size_t>(m_player)][action])
                                                                 : buttonName(set.buttons[static_cast<size_t>(m_player)][action]);
                    write(kText, size, starts[column], y + 1.0f, what, chosen && m_waiting ? kNight : kBone);
                }
            }
            // What is plugged in, lit while something on it is pressed.
            std::string plugged;
            for (int pad = 0; pad < 4; ++pad)
                if (IsGamepadAvailable(pad))
                {
                    std::string name = GetGamepadName(pad) ? GetGamepadName(pad) : "?";
                    name = name.substr(0, 26);
                    plugged += (plugged.empty() ? tr("Mandos: ") : ", ") + name;
                }
            write(kText, 21.0f, left, top + step * static_cast<float>(kLines) + 10.0f, plugged.empty() ? tr("Ningún mando conectado.") : plugged.substr(0, 70), buttonPressed(true) != 0 ? kAmber : kFaint);
        }

        // ---- Replays -----------------------------------------------------------------------------------

        static std::string length(uint64_t blanks)
        {
            char text[32];
            std::snprintf(text, sizeof(text), "%llu:%02llu", static_cast<unsigned long long>(blanks / 3600u), static_cast<unsigned long long>(blanks / 60u % 60u));
            return text;
        }

        void pageReplays(const Input &in, bool &play)
        {
            heading("Repeticiones");
            const float x = kPanelX + 8.0f, top = kPanelY + 74.0f, step = 40.0f;
            constexpr int kFit = 9;
            if (!m_listed)
            {
                m_listed = true;
                m_sessions = Replay::list(m_root / "repeticiones");
            }
            if (m_sessions.empty())
            {
                paragraph(27.0f, x, top + 10.0f, kPanelW - 20.0f, m_settings.replays ? "Aún no hay ninguna. Las próximas partidas se guardarán solas y podrás verlas aquí." : "Están apagadas. Puedes encenderlas en Ajustes.", kDim);
                return;
            }
            const bool inside = m_session >= 0 && m_session < static_cast<int>(m_sessions.size());
            const int rows = inside ? static_cast<int>(m_sessions[static_cast<size_t>(m_session)].fights.size()) + 2 : static_cast<int>(m_sessions.size());
            bool go = false;
            if (m_inPanel && !m_fresh)
            {
                if (in.up)
                    m_row = (m_row + rows - 1) % rows;
                if (in.down)
                    m_row = (m_row + 1) % rows;
                go = in.accept || (in.right && !inside);
            }
            m_row = std::clamp(m_row, 0, rows - 1);
            m_first = std::clamp(m_first, std::max(0, m_row - kFit + 1), std::max(0, std::min(m_row, rows - kFit)));
            if (const float wheel = GetMouseWheelMove(); wheel != 0.0f)
                m_row = std::clamp(m_row - static_cast<int>(wheel), 0, rows - 1);
            for (int i = m_first; i < std::min(rows, m_first + kFit); ++i)
            {
                const float y = top + step * static_cast<float>(i - m_first);
                if (over(in, kPanelX - 10.0f, y, kPanelW + 20.0f, step) && (in.moved || in.click))
                {
                    m_row = i;
                    m_inPanel = true;
                    go |= in.click;
                }
                const bool here = m_inPanel && i == m_row;
                if (here)
                    slab(kPanelX - 10.0f, y, kPanelW + 20.0f, step - 3.0f, Fade(kBlood, 0.42f), Fade(kDeep, 0.35f));
                std::string text, right;
                bool usable = true;
                if (!inside)
                {
                    const Replay::Session &s = m_sessions[static_cast<size_t>(i)];
                    const std::time_t when = static_cast<std::time_t>(s.when);
                    std::tm local{};
#if defined(_WIN32)
                    localtime_s(&local, &when);
#else
                    localtime_r(&when, &local);
#endif
                    char date[32];
                    std::strftime(date, sizeof(date), "%d/%m  %H:%M", &local);
                    text = std::string(date) + "   ";
                    if (s.room)
                        for (size_t k = 0; k < s.names.size(); ++k)
                            text += (k ? ", " : "") + s.names[k];
                    else
                        text += tr("En este PC");
                    while (measure(kText, 25.0f, text) > kPanelW - 190.0f)
                        popLetter(text);
                    usable = s.usable;
                    right = usable ? std::to_string(s.fights.size()) + tr(s.fights.size() == 1u ? " pelea" : " peleas") : tr("versión ") + s.version;
                }
                else
                {
                    const Replay::Session &s = m_sessions[static_cast<size_t>(m_session)];
                    if (i == 0)
                        text = "‹ " + tr("Volver a la lista");
                    else if (i == 1)
                        text = tr("Ver toda la sesión"), right = length(s.blanks);
                    else
                    {
                        const Replay::Fight &f = s.fights[static_cast<size_t>(i - 2)];
                        auto who = [&](int side) { return f.people[side] >= 0 && f.people[side] < static_cast<int>(s.names.size()) && !s.names[static_cast<size_t>(f.people[side])].empty() ? s.names[static_cast<size_t>(f.people[side])] : tr(f.people[side] < 0 ? "Rival" : "Jugador"); };
                        text = std::to_string(i - 1) + ".  " + who(0) + (f.winner == 0 ? tr(" (ganó)") : "") + "  vs  " + who(1) + (f.winner == 1 ? tr(" (ganó)") : "");
                        right = tr("minuto ") + length(f.from);
                    }
                }
                write(kText, 25.0f, x, y + 4.0f, text, !usable ? kFaint : here ? kBone : kDim);
                write(kText, 22.0f, kPanelX + kPanelW - 8.0f - measure(kText, 22.0f, right), y + 6.0f, right, usable ? kAmber : kFaint);
            }
            const float below = top + step * kFit + 10.0f;
            const std::string help = !m_replayMessage.empty() ? m_replayMessage
                                     : inside                 ? "Para llegar a una pelea el juego repite lo anterior sin dibujarlo, varias veces más rápido. Las del principio salen antes."
                                                              : "Solo se pueden ver con la misma versión con la que se grabaron.";
            paragraph(22.0f, x, below, kPanelW - 20.0f, help, m_replayMessage.empty() ? kDim : kAmber);
            if (!go)
                return;
            m_replayMessage.clear();
            if (!inside)
            {
                if (m_sessions[static_cast<size_t>(m_row)].usable)
                    m_session = m_row, m_row = 1, m_first = 0;
                return;
            }
            if (m_row == 0)
            {
                m_row = m_session;
                m_session = -1;
                return;
            }
            const std::u8string path = m_sessions[static_cast<size_t>(m_session)].file.u8string();
            if (m_ready && NetSession::watch(std::string(path.begin(), path.end()), m_row - 2, "en_linea/repeticion"))
                play = m_watching = true;
            else
                m_replayMessage = "No se pudo abrir esa repetición.";
        }

        // What an address belongs to, best for playing over the internet first.
        static std::pair<int, std::string> network(const std::string &address)
        {
            int a = 0, b = 0;
            std::sscanf(address.c_str(), "%d.%d", &a, &b);
            if (a == 26)
                return {0, "Radmin VPN"};
            if (a == 100 && b >= 64 && b < 128)
                return {0, "Tailscale"};
            if (a == 25)
                return {0, "Hamachi"};
            if (a == 10 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b < 32))
                return {1, "red de casa"};
            return {2, "internet"};
        }

        void stopConnecting()
        {
            NetSession::cancel();
            m_connecting = false;
            m_versus = 0.0f;
            forgetGuests();
        }

        static void typeAddress(std::string &text, int c)
        {
            if (c < 127 && text.size() < 40u && (std::isalnum(c) || c == '.' || c == ':' || c == '-'))
                text.push_back(static_cast<char>(c));
        }

        // Replaces the address with the clipboard's; one with nothing usable leaves it as it was.
        static void paste(std::string &text)
        {
            const char *clip = GetClipboardText();
            std::string fresh;
            for (; clip && *clip; ++clip)
                typeAddress(fresh, static_cast<unsigned char>(*clip));
            if (!fresh.empty())
                text = fresh;
        }

        // ---- Who plays ---------------------------------------------------------------------------------

        static void discardText()
        {
            while (GetCharPressed() > 0)
            {
            }
        }

        fs::path ownPicture() const { return m_root / "perfil" / "avatar.png"; }

        static Texture2D texture(const std::vector<uint8_t> &rgb, int size)
        {
            if (rgb.size() != static_cast<size_t>(size) * size * 3u)
                return {};
            const Image image{const_cast<uint8_t *>(rgb.data()), size, size, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8};
            const Texture2D out = LoadTextureFromImage(image);
            SetTextureFilter(out, TEXTURE_FILTER_BILINEAR);
            return out;
        }

        void loadPortraits()
        {
            for (int i = 0; i <= kAvatarCount; ++i)
            {
                m_pixels[i] = i < kAvatarCount ? decodePortrait(kAvatars[i].data, kAvatars[i].size) : loadPortrait(ownPicture());
                m_portraits[i] = texture(m_pixels[i], kPortraitSize);
            }
            if (m_pixels[m_settings.avatar].empty())
                m_settings.avatar = 0;
        }

        void useOwnPicture(const fs::path &file)
        {
            std::vector<uint8_t> rgb = loadPortrait(file);
            if (rgb.empty())
            {
                m_profileMessage = "No pude abrir esa imagen. Usa un archivo PNG o JPG.";
                return;
            }
            const Image image{rgb.data(), kPortraitSize, kPortraitSize, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8};
            std::error_code e;
            fs::create_directories(ownPicture().parent_path(), e);
            int size = 0;
            bool saved = false;
            if (unsigned char *png = ExportImageToMemory(image, ".png", &size))
            {
                std::ofstream out(ownPicture(), std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char *>(png), size);
                saved = static_cast<bool>(out.flush());
                MemFree(png);
            }
            m_profileMessage = saved ? "" : "La imagen se usará solo esta vez: no pude guardarla.";
            m_pixels[kAvatarCount] = std::move(rgb);
            UnloadTexture(m_portraits[kAvatarCount]);
            m_portraits[kAvatarCount] = texture(m_pixels[kAvatarCount], kPortraitSize);
            m_settings.avatar = kAvatarCount;
        }

        void presentMyself()
        {
            const auto &pixels = m_pixels[m_settings.avatar];
            NetSession::setPlayer({m_settings.name, shrinkPortrait(pixels, kPortraitSize, NetSession::kPortrait)});
        }

        void portrait(const Texture2D &picture, float x, float y, float size, Color border, float thick)
        {
            const Vector2 a = at(x - thick, y - thick), p = at(x, y);
            const float outer = (size + thick * 2.0f) * m_scale;
            DrawRectangleV(a, {outer, outer}, border);
            DrawRectangleV(p, {size * m_scale, size * m_scale}, mix(kNight, kDeep, 0.5f));
            if (picture.id != 0)
                DrawTexturePro(picture, {0.0f, 0.0f, static_cast<float>(picture.width), static_cast<float>(picture.height)}, {p.x, p.y, size * m_scale, size * m_scale}, {}, 0.0f, WHITE);
        }

        const Texture2D &guest(const NetSession::Member &who)
        {
            Texture2D &picture = m_guests[who.id];
            if (picture.id == 0 && who.known)
                picture = texture(who.player.portrait, NetSession::kPortrait);
            return picture;
        }
        void forgetGuests()
        {
            for (auto &picture : m_guests)
                UnloadTexture(picture.second);
            m_guests.clear();
        }
        static std::string nameOf(const NetSession::Member &who)
        {
            return !who.known ? tr("Entrando…") : who.player.name.empty() ? tr("Jugador") : who.player.name;
        }

        // Who fights first, before the game starts.
        void versus(float x, float y)
        {
            const std::vector<NetSession::Member> people = NetSession::members();
            if (people.size() < 2u)
                return;
            const float in = ease((m_time - m_versus) / 0.35f), slide = (1.0f - in) * 60.0f, size = 210.0f;
            const float left = x + 4.0f - slide, right = x + 372.0f + slide;
            y += 26.0f;
            portrait(guest(people[0]), left, y, size, kBlood, 5.0f);
            portrait(guest(people[1]), right, y, size, kAmber, 5.0f);
            const float middle = measure(kDisplay, 92.0f, "VS");
            write(kDisplay, 92.0f, x + (586.0f - middle) * 0.5f, y + 48.0f, "VS", Fade(kBone, in));
            auto centred = [&](float where, const NetSession::Member &who, const char *role)
            {
                const std::string name = nameOf(who);
                write(kLabel, 36.0f, where + (size - measure(kLabel, 36.0f, name)) * 0.5f, y + size + 16.0f, name, Fade(who.me ? kAmber : kBone, in));
                write(kText, 24.0f, where + (size - measure(kText, 24.0f, role)) * 0.5f, y + size + 62.0f, role, Fade(kDim, in));
            };
            centred(left, people[0], "Jugador 1");
            centred(right, people[1], "Jugador 2");
            if (people.size() > 2u)
            {
                write(kText, 25.0f, x, y + size + 122.0f, "Siguen", Fade(kDim, in));
                float where = x + 96.0f;
                for (size_t i = 2; i < people.size(); ++i, where += 84.0f)
                    portrait(guest(people[i]), where, y + size + 106.0f, 64.0f, people[i].me ? kAmber : kFaint, 3.0f);
            }
        }

        // As many letters as fit under a portrait.
        static constexpr int kNameLetters = 12;
        static void popLetter(std::string &text)
        {
            while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0u) == 0x80u)
                text.pop_back();
            if (!text.empty())
                text.pop_back();
        }

        void pageProfile(const Input &in)
        {
            heading("Perfil");
            constexpr int kColumns = 5, kTiles = kAvatarCount + 1;
            const float x = kPanelX + 8.0f, top = kPanelY + 92.0f;
            Settings &s = m_settings;
            if (IsFileDropped())
            {
                const FilePathList files = LoadDroppedFiles();
                if (files.count > 0)
                    useOwnPicture(fromUtf8(files.paths[0]));
                UnloadDroppedFiles(files);
            }

            bool choose = false; // a picture of their own
            if (m_inPanel && !m_fresh)
            {
                if (m_row == 0 && in.down)
                    m_row = 1, m_tile = std::clamp(s.avatar, 0, kColumns - 1);
                else if (m_row == 1)
                {
                    if (in.left && m_tile > 0)
                        --m_tile;
                    if (in.right && m_tile < kTiles - 1)
                        ++m_tile;
                    if (in.up)
                        m_tile < kColumns ? static_cast<void>(m_row = 0) : static_cast<void>(m_tile -= kColumns);
                    else if (in.down)
                        m_tile + kColumns < kTiles ? static_cast<void>(m_tile += kColumns) : static_cast<void>(m_row = 2);
                    else if (in.accept)
                        m_tile == kAvatarCount && m_pixels[kAvatarCount].empty() ? static_cast<void>(choose = true) : static_cast<void>(s.avatar = m_tile);
                }
                else if (m_row == 2 && in.up)
                    m_row = 1;
            }

            const bool field = m_inPanel && m_row == 0;
            portrait(m_portraits[s.avatar], x, top, 128.0f, kBlood, 4.0f);
            const float right = x + 158.0f;
            write(kText, 25.0f, right, top + 8.0f, "Tu nombre", kDim);
            if (in.click && over(in, right, top + 44.0f, 380.0f, 56.0f))
            {
                m_inPanel = true;
                m_row = 0;
            }
            DrawRectangleV(at(right, top + 44.0f), {380.0f * m_scale, 56.0f * m_scale}, Fade(BLACK, 0.5f));
            DrawRectangleV(at(right, top + 97.0f), {380.0f * m_scale, 3.0f * m_scale}, field ? kAmber : kFaint);
            if (field)
            {
                m_typing = true;
                for (int c = GetCharPressed(); c > 0; c = GetCharPressed())
                {
                    int letters = 0;
                    for (const char b : s.name)
                        letters += (static_cast<unsigned char>(b) & 0xC0u) != 0x80u;
                    // Those the lettering has.
                    if (letters < kNameLetters && ((c >= 32 && c < 127) || (c >= 0xA1 && c <= 0xFF)) && !(c == ' ' && s.name.empty()))
                    {
                        int bytes = 0;
                        const char *utf = CodepointToUTF8(c, &bytes);
                        s.name.append(utf, static_cast<size_t>(bytes));
                    }
                }
                if (IsKeyPressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE))
                    popLetter(s.name);
                if (in.accept && !m_fresh)
                    m_row = 1, m_tile = std::clamp(s.avatar, 0, kColumns - 1);
            }
            else
            {
                discardText();
                while (!s.name.empty() && s.name.back() == ' ')
                    s.name.pop_back();
                if (s.name.empty())
                    s.name = "Jugador";
            }
            write(kLabel, 33.0f, right + 14.0f, top + 50.0f, s.name + (field && std::fmod(m_time, 1.0f) < 0.5f ? "|" : ""), kBone);

            const float size = 102.0f, gap = 20.0f, grid = top + 154.0f;
            for (int i = 0; i < kTiles; ++i)
            {
                const float tx = x + static_cast<float>(i % kColumns) * (size + gap), ty = grid + static_cast<float>(i / kColumns) * (size + gap);
                const bool hover = over(in, tx, ty, size, size), picked = i == s.avatar, at = (m_inPanel && m_row == 1 && m_tile == i) || hover;
                portrait(m_portraits[i], tx, ty, size, picked ? kAmber : at ? kBone : Fade(kFaint, 0.5f), picked || at ? 5.0f : 2.0f);
                if (i == kAvatarCount && m_pixels[i].empty())
                    write(kDisplay, 72.0f, tx + (size - measure(kDisplay, 72.0f, "+")) * 0.5f, ty + 4.0f, "+", at ? kBone : kDim);
                if (hover && in.click)
                {
                    m_inPanel = true;
                    m_row = 1;
                    m_tile = i;
                    if (i == kAvatarCount && m_pixels[i].empty())
                        choose = true;
                    else
                        s.avatar = i;
                }
            }

            const float bottom = grid + 2.0f * (size + gap) + 2.0f;
            if (canPickFile())
                choose |= button(in, bottom, m_pixels[kAvatarCount].empty() ? "Subir mi imagen" : "Cambiar mi imagen", m_inPanel && m_row == 2);
            const float note = canPickFile() ? 312.0f : 0.0f;
            paragraph(22.0f, x + note, bottom + 2.0f, kPanelW - 20.0f - note, m_profileMessage.empty() ? "PNG o JPG. También puedes arrastrarla aquí." : m_profileMessage, m_profileMessage.empty() ? kDim : kAmber);
            if (choose && canPickFile())
            {
                const fs::path picked = pickPicture(GetWindowHandle());
                if (!picked.empty())
                    useOwnPicture(picked);
            }
        }

        // ---- Online ------------------------------------------------------------------------------------

        // Everybody in it, and for the host what they need to come in and the button that starts.
        void room(const Input &in, float x, float y)
        {
            const std::vector<NetSession::Member> people = NetSession::members();
            const int copies = m_hosting ? static_cast<int>(std::min<size_t>(m_addresses.size(), 2u)) : 0;
            const int starts = m_hosting ? copies : -1, leaves = copies + (m_hosting ? 1 : 0);
            m_row = std::clamp(m_row + (in.down ? 1 : 0) - (in.up ? 1 : 0), 0, leaves);
            if (m_hosting)
            {
                y = paragraph(25.0f, x, y, kPanelW - 20.0f, m_addresses.empty() ? "No encuentro ninguna red en este PC." : "Copia la dirección y mándasela a tus amigos:", m_addresses.empty() ? kAmber : kDim) + 4.0f;
                for (int i = 0; i < copies; ++i)
                {
                    const std::string &address = m_addresses[static_cast<size_t>(i)];
                    write(kLabel, 34.0f, x, y, address, i == 0 ? kAmber : kBone);
                    write(kText, 24.0f, x + 280.0f, y + 8.0f, network(address).second, kDim);
                    const bool copied = m_copied == i && m_time - m_copiedAt < 2.5f;
                    if (smallButton(in, x + 450.0f, y - 1.0f, copied ? "¡Copiado!" : "Copiar", m_row == i))
                    {
                        SetClipboardText(address.c_str());
                        m_copied = m_row = i;
                        m_copiedAt = m_time;
                    }
                    y += 52.0f;
                }
                y += 6.0f;
            }
            else if (!people.empty())
                y = paragraph(25.0f, x, y, kPanelW - 20.0f, tr("Estás en la sala. Empieza cuando ") + nameOf(people[0]) + tr(" lo decida."), kDim) + 14.0f;

            constexpr float kFace = 74.0f, kCell = 206.0f, kLine = 96.0f;
            for (int i = 0; i < NetSession::kRoom; ++i)
            {
                const float cx = x + 3.0f + static_cast<float>(i % 3) * kCell, cy = y + static_cast<float>(i / 3) * kLine;
                if (i >= static_cast<int>(people.size()))
                {
                    portrait({}, cx, cy, kFace, Fade(kFaint, 0.35f), 2.0f);
                    write(kText, 21.0f, cx + kFace + 12.0f, cy + 22.0f, "Libre", kFaint);
                    continue;
                }
                const NetSession::Member &who = people[static_cast<size_t>(i)];
                portrait(guest(who), cx, cy, kFace, who.me ? kAmber : i < 2 ? kBlood : kFaint, 3.0f);
                float size = 26.0f;
                const std::string name = nameOf(who);
                while (size > 15.0f && measure(kLabel, size, name) > kCell - kFace - 18.0f)
                    size -= 1.0f;
                write(kLabel, size, cx + kFace + 12.0f, cy + 6.0f, name, who.me ? kAmber : kBone);
                write(kText, 20.0f, cx + kFace + 12.0f, cy + 40.0f, who.host ? "Anfitrión" : who.ready ? std::to_string(who.ping) + " ms" : "Cargando…", who.ready || who.host ? kDim : kAmber);
            }
            y += 2.0f * kLine + 6.0f;
            bool leave = in.back;
            if (m_hosting)
            {
                const bool can = NetSession::canStart();
                if (button(in, y, can ? "Empezar" : people.size() < 2u ? "Esperando amigos" : "Un momento…", m_row == starts) && can)
                    NetSession::start();
                leave |= smallButton(in, x + 400.0f, y + 7.0f, "Cerrar la sala", m_row == leaves);
            }
            else
                leave |= button(in, y, "Salir de la sala", true);
            y += 68.0f;
            const std::string problem = NetSession::error();
            const std::string note = !problem.empty()     ? problem
                                     : people.size() > 2u ? "Pelean los dos primeros. Quien gana se queda y entra el siguiente."
                                                          : "Fuera de la misma casa, usen Radmin VPN o Tailscale.";
            paragraph(21.0f, x, y, kPanelW - 20.0f, note, problem.empty() ? kDim : kAmber);
            if (leave)
                stopConnecting();
        }

        void pageOnline(const Input &in, bool &play)
        {
            heading("En línea");
            const float x = kPanelX + 8.0f;
            float y = kPanelY + 88.0f;
            if (!m_ready)
            {
                paragraph(27.0f, x, y, kPanelW - 20.0f, "Primero instala el juego desde tu disco.", kAmber);
                return;
            }
            if (m_connecting)
            {
                // Often enough for the time a packet takes to be measured, not the time between two frames.
                NetSession::Stage stage = NetSession::poll();
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
                while ((stage == NetSession::Stage::Connecting || stage == NetSession::Stage::Room) && std::chrono::steady_clock::now() < until)
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                    stage = NetSession::poll();
                }
                if (stage == NetSession::Stage::Ready)
                {
                    if (m_versus == 0.0f)
                        m_versus = m_time;
                    versus(x, y);
                    m_online = play = m_time - m_versus > 3.0f;
                }
                else if (stage == NetSession::Stage::Failed || stage == NetSession::Stage::Idle)
                {
                    m_netMessage = NetSession::error();
                    stopConnecting();
                }
                else if (stage == NetSession::Stage::Connecting)
                {
                    y = paragraph(27.0f, x, y, kPanelW - 20.0f, tr("Buscando la sala en ") + m_settings.friendAddress + "…", kBone) + 20.0f;
                    if (button(in, y, "Cancelar", true) || in.back)
                        stopConnecting();
                }
                else
                    room(in, x, y);
                return;
            }

            y = paragraph(25.0f, x, y, kPanelW - 20.0f, "Uno crea la sala y los demás se unen con su dirección. Caben 6: pelean dos y el resto mira. Todos necesitan la misma versión.", kDim) + 14.0f;
            if (button(in, y, "Crear sala", m_inPanel && m_row == 0))
            {
                m_netMessage.clear();
                m_addresses = NetSession::localAddresses();
                std::stable_sort(m_addresses.begin(), m_addresses.end(), [](const std::string &a, const std::string &b) { return network(a).first < network(b).first; });
                presentMyself();
                m_hosting = m_connecting = NetSession::host(NetSession::kDefaultPort, "game", "en_linea");
                if (!m_connecting)
                    m_netMessage = NetSession::error();
                m_inPanel = true;
                m_row = 0;
                m_copied = -1;
                return;
            }
            y += 92.0f;
            write(kText, 25.0f, x, y, "Dirección de la sala", kDim);
            y += 38.0f;
            const bool field = m_inPanel && m_row == 1;
            if (in.click && over(in, x, y, 380.0f, 56.0f))
            {
                m_inPanel = true;
                m_row = 1;
            }
            const Vector2 corner = at(x, y);
            DrawRectangleV(corner, {380.0f * m_scale, 56.0f * m_scale}, Fade(BLACK, 0.5f));
            DrawRectangleV(at(x, y + 53.0f), {380.0f * m_scale, 3.0f * m_scale}, field ? kAmber : kFaint);
            std::string &text = m_settings.friendAddress;
            if (field)
            {
                m_typing = true;
                for (int c = GetCharPressed(); c > 0; c = GetCharPressed())
                    typeAddress(text, c);
                if ((IsKeyPressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE)) && !text.empty())
                    text.pop_back();
                if ((IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL)) && IsKeyPressed(KEY_V))
                    paste(text);
            }
            else
                discardText();
            const bool caret = field && std::fmod(m_time, 1.0f) < 0.5f;
            write(kLabel, 33.0f, x + 14.0f, y + 6.0f, text.empty() && !field ? "192.168.1.20" : text + (caret ? "|" : ""), text.empty() && !field ? kFaint : kBone);
            if (smallButton(in, x + 412.0f, y + 5.0f, "Pegar", false))
            {
                paste(text);
                m_inPanel = true;
                m_row = 1;
            }
            y += 76.0f;
            const bool go = button(in, y, "Unirme", m_inPanel && m_row == 2) || (field && in.accept && !m_fresh);
            if (go)
            {
                m_hosting = false;
                m_netMessage.clear();
                presentMyself();
                m_connecting = NetSession::join(text, "en_linea");
                if (!m_connecting)
                    m_netMessage = NetSession::error();
                m_inPanel = true;
                return;
            }
            if (m_inPanel && in.up)
                m_row = (m_row + 2) % 3;
            if (m_inPanel && in.down)
                m_row = (m_row + 1) % 3;
            if (!m_netMessage.empty())
                paragraph(25.0f, x, y + 78.0f, kPanelW - 20.0f, m_netMessage, kAmber);
        }

        // ---- Installing --------------------------------------------------------------------------------

        bool button(const Input &in, float y, const std::string &text, bool active)
        {
            const float width = measure(kLabel, 31.0f, text) + 64.0f;
            const bool hover = over(in, kPanelX, y, width, 62.0f);
            const bool lit = active || hover;
            slab(kPanelX + 12.0f, y, width, 60.0f, lit ? kBlood : Fade(kDeep, 0.9f), lit ? mix(kBlood, kDeep, 0.35f) : Fade(kDeep, 0.6f));
            write(kLabel, 31.0f, kPanelX + 36.0f, y + 9.0f, text, lit ? kBone : kDim);
            return (hover && in.click) || (active && in.accept && !m_fresh);
        }

        bool smallButton(const Input &in, float x, float y, const std::string &text, bool active)
        {
            const float width = measure(kLabel, 25.0f, text) + 40.0f;
            const bool hover = over(in, x, y, width, 46.0f);
            const bool lit = active || hover;
            slab(x, y, width, 46.0f, lit ? kBlood : Fade(kDeep, 0.9f), lit ? mix(kBlood, kDeep, 0.35f) : Fade(kDeep, 0.6f));
            write(kLabel, 25.0f, x + 19.0f, y + 6.0f, text, lit ? kBone : kDim);
            return (hover && in.click) || (active && in.accept && !m_fresh);
        }

        void install(const fs::path &image)
        {
            m_asked = true;
            m_message.clear();
            m_installer.start(image, game(), programDirectory() / "compilar");
        }

        void pageInstall(const Input &in)
        {
            if (IsFileDropped())
            {
                const FilePathList files = LoadDroppedFiles();
                if (files.count > 0 && !m_installer.running())
                {
                    m_inPanel = true;
                    install(fromUtf8(files.paths[0]));
                }
                UnloadDroppedFiles(files);
            }
            if (m_asked && m_installer.finished())
            {
                m_message = m_installer.error();
                m_ready = installed(game());
                m_asked = false;
                if (m_message.empty() && m_ready)
                {
                    m_done = true;
                    m_inPanel = false;
                    m_item = kPlay;
                    return;
                }
            }
            heading("Instalar");
            const float x = kPanelX + 8.0f;
            float y = kPanelY + 104.0f;
            if (m_installer.running())
            {
                y = paragraph(27.0f, x, y, kPanelW - 20.0f, m_installer.preparing() ? "Preparando el juego para tu PC… Solo se hace esta vez. Puedes minimizar la ventana, pero no la cierres." : "Copiando el juego de tu disco…", kBone);
                y += 14.0f;
                const float done = m_installer.progress();
                slab(kPanelX + 8.0f, y, kPanelW - 20.0f, 26.0f, Fade(kDeep, 0.8f), Fade(kDeep, 0.8f));
                if (done > 0.0f)
                    slab(kPanelX + 8.0f, y, (kPanelW - 20.0f) * done, 26.0f, kBlood, mix(kBlood, kAmber, 0.7f));
                write(kLabel, 31.0f, x, y + 36.0f, std::to_string(static_cast<int>(done * 100.0f)) + " %", kAmber);
                if (const int left = m_installer.minutesLeft(); left > 0)
                    write(kText, 25.0f, x + 100.0f, y + 41.0f, left == 1 ? tr("Falta menos de un minuto") : tr("Faltan unos ") + std::to_string(left) + tr(" minutos"), kDim);
                if (button(in, y + 100.0f, "Cancelar", true))
                    m_installer.cancel();
                return;
            }
            if (!m_message.empty())
                y = paragraph(25.0f, x, y, kPanelW - 20.0f, m_message, kAmber);
            else if (m_ready)
                y = paragraph(27.0f, x, y, kPanelW - 20.0f, "El juego ya está instalado. Si algo falla, puedes volver a copiarlo; tus partidas no se tocan.", kBone);
            else
                y = paragraph(27.0f, x, y, kPanelW - 20.0f, "Necesitas la imagen (.iso) de tu propio disco de Bloody Roar 4, versión de Estados Unidos.", kBone);
            if (!m_searched)
            {
                m_searched = true;
                if (m_images.empty())
                    m_images = findDiscImages(m_root);
            }
            y += 20.0f;
            int buttons = 0;
            if (!m_ready && copied(game()))
            {
                y = paragraph(25.0f, x, y, kPanelW - 20.0f, "Los archivos de tu disco ya están copiados; falta preparar el juego para tu PC. Tarda unos minutos.", kDim) + 10.0f;
                if (button(in, y, "Preparar el juego", m_inPanel && m_row == buttons))
                    install({});
                y += 84.0f;
                ++buttons;
            }
            if (!m_images.empty())
            {
                y = paragraph(25.0f, x, y, kPanelW - 20.0f, tr("Encontré: ") + utf8(m_images.front().filename()), kDim) + 10.0f;
                if (button(in, y, m_ready ? "Volver a instalar" : "Instalar este disco", m_inPanel && m_row == buttons))
                    install(m_images.front());
                y += 84.0f;
                ++buttons;
            }
            if (canPickFile())
            {
                if (button(in, y, m_images.empty() ? "Elegir mi disco" : "Elegir otro archivo", m_inPanel && m_row == buttons))
                {
                    const fs::path picked = pickDiscImage(GetWindowHandle());
                    if (!picked.empty())
                        install(picked);
                }
                y += 84.0f;
                ++buttons;
            }
            if (m_inPanel && buttons > 0)
            {
                if (in.up)
                    m_row = (m_row + buttons - 1) % buttons;
                if (in.down)
                    m_row = (m_row + 1) % buttons;
                m_row = std::min(m_row, buttons - 1);
            }
            if (buttons < 3)
                paragraph(25.0f, x, y + 4.0f, kPanelW - 20.0f, "También puedes arrastrar el archivo a esta ventana.", kDim);
        }

        fs::path m_root, m_marker;
        Settings m_settings;
        bool m_ready = false, m_searched = false, m_done = false, m_asked = false;
        std::vector<fs::path> m_images;
        Installer m_installer;
        std::string m_message, m_notice;

        int m_item = kPlay, m_row = 0;
        bool m_inPanel = false;
        bool m_connecting = false, m_hosting = false, m_typing = false, m_online = false;
        std::vector<std::string> m_addresses;
        int m_copied = -1; // which address was copied last, and when
        float m_copiedAt = 0.0f;
        std::string m_netMessage, m_profileMessage;
        std::array<std::vector<uint8_t>, kAvatarCount + 1> m_pixels; // the last is their own picture
        std::array<Texture2D, kAvatarCount + 1> m_portraits{};
        std::map<int, Texture2D> m_guests; // by the id they have in the room
        int m_tile = 0;
        int m_player = 0, m_column = 0; // on the page of the controls
        bool m_waiting = false;         // for the key or button that will be used
        bool m_held = false;            // what opened the wait is still down
        std::vector<Replay::Session> m_sessions;
        bool m_listed = false, m_watching = false;
        int m_session = -1; // the one whose fights are shown
        int m_first = 0;    // of the rows that fit
        std::string m_replayMessage;
        float m_versus = 0.0f; // since when both players are shown
        bool m_fresh = false; // the press that opened a page is not one on it
        float m_time = 0.0f, m_slab = 0.0f, m_dim = 0.0f;
        float m_scale = 0.0f;
        Vector2 m_offset{};
        RenderTexture2D m_canvas{};
        std::array<Tune, 2> m_tunes;
        std::vector<Media> m_frames;
        std::array<Texture2D, 2> m_film{};
        std::array<int, 2> m_shownFrame{-1, -1};
        std::map<std::pair<int, int>, Font> m_fonts;
    };

    // The folder with the game: next to the program, or one up, or wherever the program is.
    fs::path findRoot()
    {
        std::error_code e;
        const fs::path here = programDirectory(), up = here.parent_path();
        for (const fs::path &folder : {fs::current_path(e), here, up})
            if (copied(folder / "game"))
                return folder;
        if (!GameModule::separate() && (fs::is_directory(up / "game", e) || fs::is_directory(up / "disc", e)))
            return up;
        return here;
    }
}

std::string RunLauncher()
{
    const fs::path root = findRoot();
    std::error_code e;
    fs::current_path(root, e);
    fs::create_directories("logs", e);
    if (!std::getenv("PS2X_LAUNCHER_CONSOLE"))
    {
        // The last ones are kept: whoever opens the menu again to look for them would have lost them.
        if (fs::exists("logs/jugar.err.log", e) && fs::file_size("logs/jugar.err.log", e) > 0u)
            for (const char *kind : {"out", "err"})
                for (int i = 4; i >= 0; --i)
                    fs::rename(fs::path("logs") / ("jugar" + (i == 0 ? std::string() : "-" + std::to_string(i)) + "." + kind + ".log"),
                               fs::path("logs") / ("jugar-" + std::to_string(i + 1) + "." + kind + ".log"), e);
        if (!std::freopen("logs/jugar.out.log", "w", stdout) || !std::freopen("logs/jugar.err.log", "w", stderr))
            return {};
        std::setvbuf(stderr, nullptr, _IONBF, 0);
    }

    Menu menu(root);
    if (!menu.run())
        return {};

    const Settings &s = menu.settings();
    setEnvironment("PS2X_GS", s.gpu ? "gl" : "cpu");
    setEnvironment("PS2X_GS_SCALE", std::to_string(s.scale).c_str());
    setEnvironment("PS2X_FULLSCREEN", s.fullScreen ? "1" : nullptr);
    setEnvironment("PS2X_BRIGHTNESS", std::to_string(s.brightness).c_str());
    setEnvironment("PS2X_FILTER", std::to_string(s.filter).c_str());
    setEnvironment("PS2X_SHOW_FPS", s.counter ? "1" : "0");
    setEnvironment("PS2X_SETTINGS_FILE", "ajustes.ini");
    setEnvironment("PS2X_HD", s.sharp ? "1" : "0");
    setEnvironment("PS2X_HD_FOLDER", s.gpu ? "texturas_hd" : nullptr);
    setEnvironment("PS2X_SMOOTH", s.smooth ? "1" : "0");
    setEnvironment("PS2X_KEYS1", Controls::text(s.controls.keys[0]).c_str());
    setEnvironment("PS2X_KEYS2", Controls::text(s.controls.keys[1]).c_str());
    setEnvironment("PS2X_BUTTONS1", Controls::text(s.controls.buttons[0]).c_str());
    setEnvironment("PS2X_BUTTONS2", Controls::text(s.controls.buttons[1]).c_str());
    if (s.replays && !menu.watching())
        Replay::keep("repeticiones", 20);
    setEnvironment("PS2X_ROOM_MUSIC", s.music ? "1" : "0");
    setEnvironment("PS2X_PERF_LOG", "1");
    setEnvironment("PS2X_WATCHDOG", "10");
    // An online game has cards of its own, the host's on both sides.
    setEnvironment("PS2X_MC_ROOT", menu.online() ? "en_linea/mc0" : menu.watching() ? "en_linea/repeticion/mc0" : nullptr);
    if (s.gpu)
    {
        // Gone again once the game has run for a while: see Menu().
        const fs::path marker = menu.marker();
        std::ofstream(marker) << "1";
        std::thread([marker]()
                    {
            std::this_thread::sleep_for(std::chrono::seconds(12));
            std::error_code ignored;
            fs::remove(marker, ignored); })
            .detach();
    }
    return std::string("game/") + kBootFile;
}
